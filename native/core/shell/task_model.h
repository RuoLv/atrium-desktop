// Task model for the bar: pinned apps plus running app windows, grouped per
// application (D13). Lives on the UI thread (WinEvent hooks need its message
// loop); the bar reads immutable snapshots.
#pragma once

#include "icon_image.h"
#include "pinned_app.h"
#include "shell/app_processes.h"
#include "shell/icon_pack.h"

#include <windows.h>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

struct IVirtualDesktopManager;

namespace atrium {

// An app with a notification-area icon now.
struct TaskTrayApp {
    std::wstring exe;
    std::wstring packageFamily;
    bool operator==(const TaskTrayApp&) const = default;
};

struct TaskItem {
    std::wstring key;   // stable grouping key: lowercase AUMID if known, else lowercase exe path
    std::wstring name;  // pinned name, else window/app display name
    bool pinned = false;
    int pinIndex = -1;  // position in the pin list, -1 if not pinned
    std::vector<HWND> windows; // visible app windows of this group, most recently active first
    bool active = false;       // one of `windows` is the foreground window
    bool attention = false;    // a window is flashing (FlashWindowEx / HSHELL_FLASH)
    int badge = 0;             // > 0: unread count from window title (or injected by host)
    uint64_t iconVersion = 0;  // changes when the icon should be fetched again
    bool multipleWindows = false;
    uint32_t pid = 0;
    std::vector<HWND> flashing; // those of `windows` that flash
    // True while the app has a visible window or a notification-area icon.
    bool running = false;
};

bool AllowsMultipleWindows(const PinnedApp& app);

enum class CloseAction { SkipDisabled, SendWmClose, PostSysCommandClose };
using CloseWindowDecision = CloseAction;

// Chooses how CloseWindow() requests closure: windows without WS_SYSMENU drop
// SC_CLOSE in DefWindowProc and require WM_CLOSE directly.
inline CloseWindowDecision DecideCloseWindow(LONG_PTR style, bool hasCaption, bool hung, UINT scCloseMenuState)
{
    if ((style & WS_SYSMENU) == 0)
        return CloseAction::SendWmClose;
    if (!hung && hasCaption && scCloseMenuState != UINT(-1) && (scCloseMenuState & (MF_DISABLED | MF_GRAYED)) != 0)
        return CloseAction::SkipDisabled;
    return CloseAction::PostSysCommandClose;
}

class TaskModel {
public:
    // Calls `onChanged` on the UI thread (coalesced, at most every ~30 ms)
    // whenever Snapshot() would return something different.
    TaskModel(HWND uiWindow, std::function<void()> onChanged, const std::function<bool(const std::wstring&)>& openExisting = {});
    ~TaskModel();
    TaskModel(const TaskModel&) = delete;
    TaskModel& operator=(const TaskModel&) = delete;

    // Pinned items first in pin order, then running unpinned groups in the
    // order they first appeared. Unpinned groups are omitted if !showRunning,
    // unless `all` (Stage Manager sees every app).
    std::vector<TaskItem> Snapshot(bool all = false) const;

    void SetPins(const std::vector<PinnedApp>& pins);
    void SetShowRunning(bool show);
    // Apps with a notification-area icon now. A pinned app without windows keeps
    // its running dot while it has one, and the dot goes with the icon.
    void SetTrayApps(std::vector<TaskTrayApp> apps);
    // A window flashed for attention (HSHELL_FLASH), also a hidden one (WeChat in the tray flashes
    // its window for a message); called on the UI thread, while that window is not in front.
    void SetOnFlash(std::function<void(HWND)> onFlash);
    void SetOnForeground(std::function<void(HWND)> onForeground);
    // Top-level windows, including owned flyouts that have no task entry.
    void SetOnWindowVisibility(std::function<void(HWND, bool)> callback);

    // Icon for an item at `sizePx` (square), cached per key and size. Never
    // blocks for long: returns empty until loaded, then onChanged fires.
    IconImage Icon(const std::wstring& key, int sizePx);
    // The active pack's picture for one of the bar's own entries (#start, #launchpad, …), decoded
    // off the UI thread and cached per key and size. Empty until loaded; the bar relayouts when it
    // finishes.
    IconImage EntryIcon(const std::wstring& key, IconPackSlot slot, int sizePx);
    // Pictures of the active icon pack replace an app's own icon (docs/ICON-PACKS.md); nullptr
    // returns to the Windows icons. Applied to every item's next read.
    void SetIconPack(std::shared_ptr<IconPack> pack);
    // Every item is read again (a pack was switched): the bar fetches its icons anew.
    void ReloadIcons();
    // A bar entry's pack picture was decoded (on the UI thread, after the worker's ready message).
    void SetOnEntryIconsChanged(std::function<void()> onChanged);

    // Left click, like the Windows taskbar: no window -> launch; one window ->
    // minimize if it is the foreground window, otherwise restore and activate;
    // several windows -> activate the next one in turn.
    void Activate(const std::wstring& key, HMONITOR monitor = nullptr); // monitor restricts cycling to this taskbar's windows
    // Middle click / Shift+click: start another instance, or bring the running one forward unless
    // multiple windows are allowed. `newWindow` (the menu's Open New Window) always starts another.
    void Launch(const std::wstring& key, bool newWindow = false);
    // Audio sessions follow the actual app behind a pinned launcher, including tray apps.
    // Web apps sharing a browser's audio identity cannot safely be controlled independently.
    std::vector<AppProcessIdentity> AudioTargets(const std::wstring& key) const;
    // End the entire application, including tray processes and child helpers.
    bool CanTerminate(const std::wstring& key) const;
    void Terminate(const std::wstring& key);
    // A window's own icon (barCombine off): as Activate for an app with that one window.
    void ToggleWindow(HWND window);
    // One window of a group (the window previews): restore and bring it to the front, or close it.
    static void ActivateWindow(HWND window);
    // Same, without invoking the UI-thread restore animation (safe from StageManager's worker).
    static void ActivateWindowDirect(HWND window);
    // An animation that plays a window's minimize or restore by these clicks (the genie): given the window
    // and the step itself, it returns true to take the step over and run it when it is ready. UI thread.
    using WindowStep = std::function<bool(HWND, std::function<void()>)>;
    static void SetWindowSteps(WindowStep minimizing, WindowStep restoring);
    // True means the native close command was queued; the application still
    // owns confirmation, cancellation and close-to-tray behavior.
    static bool CloseWindow(HWND window);
    // A pin for a running unpinned item (to append to settings).
    PinnedApp PinFor(const std::wstring& key) const;
    // The path a pinned item was pinned from (a shortcut when that is what was
    // pinned): the shell's menus and AppUserModelID live there, not on the exe.
    std::wstring PinTarget(const std::wstring& key) const;
    // Brings a window of the group to the front (never minimizes or launches);
    // when `pid` is non-zero, targets that specific instance. Returns true if one was shown.
    bool Show(const std::wstring& key, DWORD pid = 0);
    // Moves a running unpinned group to `toIndex` among the unpinned groups.
    void MoveRunning(const std::wstring& key, int toIndex);
    // Files dropped on an item: open them with that app.
    bool CanOpenFiles(const std::wstring& key) const;
    bool OpenFiles(const std::wstring& key, const std::vector<std::wstring>& files);
    // The desktop exe behind an item ("open file location"); empty for packaged apps.
    std::wstring FileLocation(const std::wstring& key) const;

    // The user's current Windows taskbar pins (desktop apps, from
    // %APPDATA%\Microsoft\Internet Explorer\Quick Launch\User Pinned\TaskBar).
    static std::vector<PinnedApp> ImportWindowsPins();

    // Reloads failed icons immediately once AppCatalog finishes its initial refresh.
    void OnCatalogLoaded();

    // Forwarded from the UI window procedure; returns true if handled.
    bool HandleMessage(UINT msg, WPARAM wp, LPARAM lp);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

namespace detail {

struct LaunchPlan {
    std::wstring file, args, dir;
};

struct TaskFallbackRunner {
    TaskFallbackRunner() = default;
    virtual ~TaskFallbackRunner() = default;
    TaskFallbackRunner(const TaskFallbackRunner&) = delete;
    TaskFallbackRunner& operator=(const TaskFallbackRunner&) = delete;
    virtual void Queue(std::optional<LaunchPlan> plan, std::wstring exe) = 0;
};

std::unique_ptr<TaskFallbackRunner> CreateFallbackRunner(HWND ui, UINT restoreMsg);
std::wstring AppsFolderPath(const std::wstring& aumid);
bool IsPackagedPath(const std::wstring& path);
std::wstring PackagedAumidForExe(const std::wstring& exe);
std::wstring TaskProcessImagePath(HANDLE process);
// The hidden main window of a running exe (an app closed to its tray icon), or null.
HWND FindHiddenMainWindowForExe(const std::wstring& exe, DWORD targetPid = 0);
bool ExecTaskLaunch(const std::wstring& file, const std::wstring& args, const std::wstring& dir, bool noAsync = false);
bool ProcessRuns(const std::wstring& exe);
std::optional<LaunchPlan> BuildLaunchPlan(const PinnedApp* pin, const std::wstring& aumid, const std::wstring& exePath, const std::wstring& key,
                                          const std::wstring& relaunchCommand = {});
bool OpenFilesWithTaskApp(const std::wstring& desktopExe, const std::wstring& aumid, const std::vector<std::wstring>& files);
bool SendTaskSysCommand(HWND h, WPARAM command);
void RaiseTaskWindow(HWND h, HWND ui, UINT restoreMsg, const std::function<void(HWND)>& deferActivate, const std::function<bool(HWND)>& isPending);

// Window identity, scanning, and pin resolution helpers (task_model_windows.cpp).
struct TaskWinInfo {
    DWORD pid = 0;
    std::wstring exePath;
    std::wstring aumid;
    std::wstring key;
    ULONGLONG created = 0;
    bool webApp = false;
    std::wstring launcher;
    std::wstring relaunchCommand;
    std::wstring relaunchIcon;
    std::wstring relaunchName;
};

struct TaskPin {
    PinnedApp app;
    std::wstring key, target, exe, aumid;
    bool multipleWindows = false;
    bool specific = false;
    bool webApp = false;
    bool installedWebApp = false;
    bool plainExplorer = false;
};

std::wstring TaskHwndKey(HWND h);
TaskWinInfo ComputeTaskWinInfo(HWND h, DWORD pid, const wchar_t* cls);
bool IsTaskAppWindow(HWND h, DWORD previousPid, IVirtualDesktopManager* desktops, DWORD& pid, wchar_t* cls, int clsCap, std::wstring& title);
bool ReadTaskLink(const std::wstring& path, std::wstring& target, std::wstring& aumid, std::wstring* args = nullptr);
std::wstring TaskFileDescription(const std::wstring& path);
std::wstring TaskShellDisplayName(const std::wstring& parsingName);
bool TaskWindowDirectIcon(HWND h, int size, IconImage& out);
bool TaskWindowIcon(HWND h, int size, IconImage& out);
TaskPin ResolveTaskPin(const PinnedApp& app);

// Background icon and display-name worker (task_model_icons.cpp).
struct TaskIconWindow {
    HWND hwnd;
    DWORD pid;
    bool StillOwned() const;
};

struct TaskIconSource {
    std::wstring aumid, pinPath, exePath;
    std::wstring relaunchIcon, relaunchName;
    bool webApp = false;
    bool installedWebApp = false;
    std::vector<TaskIconWindow> windows;
    std::wstring Signature() const;
};

class TaskIconWorker {
public:
    using IconLoaderFn = std::function<bool(const TaskIconSource& source, int sizePx, IconImage& out, bool& hostOnly)>;

    TaskIconWorker(HWND ui, UINT readyMsg, IconLoaderFn loader = {});
    ~TaskIconWorker();
    TaskIconWorker(const TaskIconWorker&) = delete;
    TaskIconWorker& operator=(const TaskIconWorker&) = delete;

    IconImage GetOrRequest(const std::wstring& key, int sizePx, const TaskIconSource& source, const std::wstring& displayName = {});
    IconImage GetOrRequestSlot(const std::wstring& key, int sizePx, IconPackSlot slot);
    void RequestName(const std::wstring& key, const TaskIconSource& source);
    void SyncLiveKeys(const std::unordered_set<std::wstring>& liveKeys);
    void RetryFailedIcons();
    void SetIconPack(std::shared_ptr<IconPack> pack);
    void TakeReady(std::vector<std::wstring>& doneIcons, std::vector<std::pair<std::wstring, std::wstring>>& doneNames);

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace detail

} // namespace atrium
