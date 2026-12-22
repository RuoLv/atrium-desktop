// Task launch, single-instance fallback, window activation, and file opening helpers.
#include "shell/task_model.h"
#include "shell/messengers.h"
#include "shell/shell_icon.h"
#include "shell/shell_launch.h"
#include "shell/task_rules.h"

#include "log.h"
#include "win32_path.h"

#include <windows.h>
#include <dwmapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <tlhelp32.h>

#include <winrt/base.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace atrium::detail {

namespace {

// Quotes a single command-line argument according to CommandLineToArgvW rules.
std::wstring QuoteArg(const std::wstring& arg)
{
    std::wstring out(1, L'"');
    size_t bs = 0;
    for (wchar_t ch : arg) {
        if (ch == L'\\') {
            ++bs;
        } else {
            out.append(ch == L'"' ? bs * 2 + 1 : bs, L'\\');
            out.push_back(ch);
            bs = 0;
        }
    }
    return out.append(bs * 2, L'\\') + L'"';
}

// Whether a program shows a window of its own (any visible, unowned, ordinary one).
bool ShowsAppWindow(const std::wstring& exe)
{
    struct Look {
        const std::wstring* exe;
        bool found = false;
    } look{&exe};
    EnumWindows(
        [](HWND h, LPARAM l) -> BOOL {
            auto& k = *reinterpret_cast<Look*>(l);
            if (IsWindowVisible(h) == FALSE)
                return TRUE;
            const DWORD style = static_cast<DWORD>(GetWindowLongW(h, GWL_STYLE));
            const DWORD ex = static_cast<DWORD>(GetWindowLongW(h, GWL_EXSTYLE));
            const bool owned = GetWindow(h, GW_OWNER) != nullptr;
            DWORD cloaked = 0;
            DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
            RECT r{};
            if (!GetWindowRect(h, &r))
                return TRUE;
            if (!IsVisibleAppWindowCandidate(style, ex, owned, cloaked != 0, r.right - r.left, r.bottom - r.top))
                return TRUE;
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
                wchar_t path[MAX_PATH * 2];
                DWORD size = DWORD(std::size(path));
                k.found = QueryFullProcessImageNameW(p, 0, path, &size) && _wcsicmp(path, k.exe->c_str()) == 0;
                CloseHandle(p);
            }
            return !k.found;
        },
        reinterpret_cast<LPARAM>(&look));
    return look.found;
}

} // namespace

HWND FindHiddenMainWindowForExe(const std::wstring& exe, DWORD targetPid)
{
    // WeChat and QQ keep login and internal windows around. Only the app can
    // reopen a closed chat through its tray callback, even with the right PID.
    if (IsMultiInstanceMessenger(exe))
        return nullptr;
    struct Look {
        const std::wstring* exe;
        DWORD targetPid;
        std::vector<HWND> hwnds;
        std::vector<HiddenWindow> candidates;
    } look{&exe, targetPid};
    EnumWindows(
        [](HWND h, LPARAM l) -> BOOL {
            auto& k = *reinterpret_cast<Look*>(l);
            const DWORD style = static_cast<DWORD>(GetWindowLongW(h, GWL_STYLE));
            const DWORD ex = static_cast<DWORD>(GetWindowLongW(h, GWL_EXSTYLE));
            const bool owned = GetWindow(h, GW_OWNER) != nullptr;
            const bool visible = IsWindowVisible(h) != FALSE;
            const bool enabled = IsWindowEnabled(h) != FALSE;
            DWORD cloaked = 0;
            DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
            wchar_t cls[128] = {};
            GetClassNameW(h, cls, ARRAYSIZE(cls));
            wchar_t title[512] = {};
            InternalGetWindowText(h, title, ARRAYSIZE(title));
            if (!IsHiddenMainWindowCandidate(visible, owned, style, ex, enabled, cloaked != 0, title, cls))
                return TRUE;
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            if (k.targetPid != 0 && pid != k.targetPid)
                return TRUE;
            winrt::handle p(pid ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid) : nullptr);
            RECT r{};
            if (!p || _wcsicmp(TaskProcessImagePath(p.get()).c_str(), k.exe->c_str()) != 0 || !GetWindowRect(h, &r))
                return TRUE;
            k.hwnds.push_back(h);
            k.candidates.push_back({r, style, ex, owned, enabled, cloaked != 0, title[0] != L'\0', IsSystemHelperWindowClass(cls)});
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&look));
    const int index = PickHiddenMainWindow(look.candidates);
    return index >= 0 ? look.hwnds[size_t(index)] : nullptr;
}

namespace {

class FallbackRunnerImpl final : public TaskFallbackRunner {
public:
    FallbackRunnerImpl(HWND ui, UINT restoreMsg) : ui_(ui), restoreMsg_(restoreMsg), thread_([this] { Main(); }) {}

    ~FallbackRunnerImpl() override
    {
        {
            std::lock_guard g(mutex_);
            stop_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable())
            thread_.join();
    }

    FallbackRunnerImpl(const FallbackRunnerImpl&) = delete;
    FallbackRunnerImpl& operator=(const FallbackRunnerImpl&) = delete;

    void Queue(std::optional<LaunchPlan> plan, std::wstring exe) override
    {
        {
            std::lock_guard g(mutex_);
            ++gen_;
            pending_.emplace(FallbackJob{std::move(plan), std::move(exe)});
        }
        cv_.notify_all();
    }

private:
    struct FallbackJob {
        std::optional<LaunchPlan> plan;
        std::wstring exe;
    };

    bool WaitForWindow(std::unique_lock<std::mutex>& lk, const std::wstring& exe, uint64_t gen, int polls)
    {
        for (int i = 0; i < polls; ++i) {
            if (cv_.wait_for(lk, std::chrono::milliseconds(100), [&] { return stop_ || gen_ != gen; }))
                return true;
            lk.unlock();
            const bool shown = ShowsAppWindow(exe);
            lk.lock();
            if (shown || stop_ || gen_ != gen)
                return true;
        }
        return false;
    }

    void Main()
    {
        for (std::unique_lock lk(mutex_);;) {
            cv_.wait(lk, [&] { return stop_ || pending_.has_value(); });
            if (stop_)
                return;
            const FallbackJob job = std::move(*pending_);
            const uint64_t gen = gen_;
            pending_.reset();
            if (job.plan) {
                if (WaitForWindow(lk, job.exe, gen, 30))
                    continue;
                lk.unlock();
                Log(L"tasks: %s showed no window from its tray icon: started", PathFindFileNameW(job.exe.c_str()));
                const bool started = ExecTaskLaunch(job.plan->file, job.plan->args, job.plan->dir, true);
                lk.lock();
                if (!started || stop_ || gen_ != gen)
                    continue;
            }
            if (WaitForWindow(lk, job.exe, gen, 30))
                continue;
            lk.unlock();
            if (HWND h = FindHiddenMainWindowForExe(job.exe)) {
                Log(L"tasks: %s showed no window after launch: restoring hidden window", PathFindFileNameW(job.exe.c_str()));
                ShowWindowAsync(h, IsIconic(h) ? SW_RESTORE : SW_SHOW);
                if (restoreMsg_)
                    PostMessageW(ui_, restoreMsg_, 0, reinterpret_cast<LPARAM>(h));
            }
            lk.lock();
        }
    }

    HWND ui_;
    UINT restoreMsg_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::optional<FallbackJob> pending_;
    uint64_t gen_ = 0;
    bool stop_ = false;
    std::thread thread_;
};

} // namespace

std::unique_ptr<TaskFallbackRunner> CreateFallbackRunner(HWND ui, UINT restoreMsg) { return std::make_unique<FallbackRunnerImpl>(ui, restoreMsg); }

std::wstring AppsFolderPath(const std::wstring& aumid) { return ShellParsingName(aumid); }

bool IsPackagedPath(const std::wstring& path) { return Lower(path).find(L"\\windowsapps\\") != std::wstring::npos; }

std::wstring PackagedAumidForExe(const std::wstring& exe)
{
    const size_t at = Lower(exe).find(L"\\windowsapps\\");
    const size_t start = at == std::wstring::npos ? std::wstring::npos : at + 13;
    const size_t end = start == std::wstring::npos ? std::wstring::npos : exe.find(L'\\', start);
    if (end == std::wstring::npos)
        return {};
    const std::wstring folder = exe.substr(start, end - start);
    const size_t first = folder.find(L'_'), last = folder.rfind(L'_');
    if (first == std::wstring::npos || last == first)
        return {};
    const std::wstring family = folder.substr(0, first) + L"_" + folder.substr(last + 1);
    HANDLE file = CreateFileW((exe.substr(0, end) + L"\\AppxManifest.xml").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return {};
    std::string xml(size_t(std::min<DWORD>(GetFileSize(file, nullptr), 1u << 20)), '\0');
    DWORD got = 0;
    ReadFile(file, xml.data(), DWORD(xml.size()), &got, nullptr);
    CloseHandle(file);
    xml.resize(got);
    const std::string id = SelectPackagedAppIdFromManifest(xml, winrt::to_string(exe.substr(end + 1)));
    return id.empty() ? std::wstring() : family + L"!" + std::wstring(winrt::to_hstring(id));
}

std::wstring TaskProcessImagePath(HANDLE process)
{
    std::wstring buf(512, L'\0');
    for (;;) {
        DWORD n = static_cast<DWORD>(buf.size());
        if (QueryFullProcessImageNameW(process, 0, buf.data(), &n)) {
            buf.resize(n);
            return buf;
        }
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || buf.size() >= 32768)
            return {};
        buf.resize(buf.size() * 2);
    }
}

bool ExecTaskLaunch(const std::wstring& file, const std::wstring& args, const std::wstring& dir, bool noAsync)
{
    if (file.empty())
        return false;
    LaunchRequest req;
    req.target = file;
    req.parameters = args;
    req.workingDirectory = dir;
    if (file.starts_with(L"shell:AppsFolder\\"))
        req.kind = LaunchTargetKind::AppUserModelId;
    else if (StartsWithCaseInsensitive(file, L"shell:"))
        req.kind = LaunchTargetKind::Uri;
    else if (IsLink(file))
        req.kind = LaunchTargetKind::Shortcut;
    else
        req.kind = LaunchTargetKind::Executable;
    req.privilege = LaunchPrivilege::ShellDefault;
    req.noAsync = noAsync;
    req.preferExplorerShell = req.kind != LaunchTargetKind::AppUserModelId || req.parameters.empty();

    if (!noAsync) {
        ShellLaunchAsync(std::move(req));
        Log(L"tasks: queued launch %s", file.c_str());
        return true;
    }
    const LaunchResult result = ShellLaunch(req);
    if (result.outcome != LaunchOutcome::Succeeded) {
        Log(L"tasks: launch of %s failed (%lu)", file.c_str(), result.error);
        return false;
    }
    Log(L"tasks: started %s", file.c_str());
    return true;
}

bool ProcessRuns(const std::wstring& exe)
{
    const wchar_t* name = PathFindFileNameW(exe.c_str());
    bool found = false;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W pe{sizeof(pe)};
    for (BOOL ok = snap != INVALID_HANDLE_VALUE && Process32FirstW(snap, &pe); ok && !found; ok = Process32NextW(snap, &pe)) {
        if (_wcsicmp(pe.szExeFile, name) != 0)
            continue;
        winrt::handle p(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID));
        const std::wstring image = p ? TaskProcessImagePath(p.get()) : std::wstring{};
        found = !image.empty() && (_wcsicmp(image.c_str(), exe.c_str()) == 0 || FinalPathFolded(image) == FinalPathFolded(exe));
    }
    if (snap != INVALID_HANDLE_VALUE)
        CloseHandle(snap);
    return found;
}

namespace {

std::wstring ParentDirOf(const std::wstring& path) { return ParentDirectoryPath(path); }

std::optional<LaunchPlan> BuildPinnedLaunchPlan(const PinnedApp& pin, const std::wstring& relaunchCommand)
{
    // The registered shell entry survives replacement of the versioned executable.
    if (!pin.aumid.empty() && pin.args.empty() && !VersionedAppRoot(pin.path).empty() && GetFileAttributesW(pin.path.c_str()) == INVALID_FILE_ATTRIBUTES)
        return LaunchPlan{AppsFolderPath(pin.aumid), {}, {}};
    if (!pin.path.empty() && IsPackagedPath(pin.path) && !IsLink(pin.path)) {
        const std::wstring id = !pin.aumid.empty() ? pin.aumid : PackagedAumidForExe(pin.path);
        if (!id.empty())
            return LaunchPlan{AppsFolderPath(id), {}, {}};
        Log(L"tasks: pin %s is a packaged program without an app id", pin.name.c_str());
    }
    if (!pin.path.empty() && !IsLink(pin.path) && pin.args.empty() && IsWebApp(pin.aumid, pin.args)) {
        std::wstring relaunchExe, relaunchArgs;
        if (!relaunchCommand.empty() && SplitCommandLine(relaunchCommand, relaunchExe, relaunchArgs))
            return LaunchPlan{relaunchExe, relaunchArgs, ParentDirOf(relaunchExe)};
        if (!pin.aumid.empty())
            return LaunchPlan{AppsFolderPath(pin.aumid), {}, {}};
    }
    if (!pin.path.empty()) {
        const bool link = IsLink(pin.path);
        return LaunchPlan{pin.path, link ? std::wstring() : pin.args, link ? std::wstring() : ParentDirOf(pin.path)};
    }
    if (!pin.aumid.empty())
        return LaunchPlan{AppsFolderPath(pin.aumid), {}, {}};
    Log(L"tasks: pin %s has nothing to launch", pin.name.c_str());
    return std::nullopt;
}

} // namespace

std::optional<LaunchPlan> BuildLaunchPlan(const PinnedApp* pin, const std::wstring& aumid, const std::wstring& exePath, const std::wstring& key,
                                          const std::wstring& relaunchCommand)
{
    if (pin)
        return BuildPinnedLaunchPlan(*pin, relaunchCommand);
    if (!relaunchCommand.empty() && IsWebApp(aumid, relaunchCommand)) {
        std::wstring relaunchExe, relaunchArgs;
        if (SplitCommandLine(relaunchCommand, relaunchExe, relaunchArgs))
            return LaunchPlan{relaunchExe, relaunchArgs, ParentDirOf(relaunchExe)};
    }
    const bool packaged = IsPackagedPath(exePath);
    if (!exePath.empty() && !packaged)
        return LaunchPlan{exePath, {}, ParentDirOf(exePath)};
    const std::wstring resolvedAumid = !aumid.empty() ? aumid : packaged ? PackagedAumidForExe(exePath) : std::wstring();
    if (!resolvedAumid.empty())
        return LaunchPlan{AppsFolderPath(resolvedAumid), {}, {}};
    Log(L"tasks: no way to start %s", key.c_str());
    return std::nullopt;
}

bool OpenFilesWithTaskApp(const std::wstring& desktopExe, const std::wstring& aumid, const std::vector<std::wstring>& files)
{
    if (files.empty())
        return false;
    if (!desktopExe.empty()) {
        std::wstring args;
        for (const auto& f : files)
            args += (args.empty() ? L"" : L" ") + QuoteArg(f);
        Log(L"tasks: opening %zu file(s) with %s", files.size(), desktopExe.c_str());
        return ExecTaskLaunch(desktopExe, args, ParentDirectoryPath(desktopExe));
    }
    if (aumid.empty())
        return false;
    winrt::com_ptr<IApplicationActivationManager> aam;
    if (FAILED(CoCreateInstance(CLSID_ApplicationActivationManager, nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(aam.put()))))
        return false;
    std::vector<PIDLIST_ABSOLUTE> ids;
    for (const auto& f : files) {
        PIDLIST_ABSOLUTE id = nullptr;
        if (SUCCEEDED(SHParseDisplayName(f.c_str(), nullptr, &id, 0, nullptr)))
            ids.push_back(id);
    }
    winrt::com_ptr<IShellItemArray> array;
    bool ok = !ids.empty() && SUCCEEDED(SHCreateShellItemArrayFromIDLists(UINT(ids.size()), const_cast<PCIDLIST_ABSOLUTE_ARRAY>(ids.data()), array.put()));
    DWORD pid = 0;
    ok = ok && SUCCEEDED(aam->ActivateForFile(aumid.c_str(), array.get(), L"open", &pid));
    if (ok)
        Log(L"tasks: opening %zu file(s) with %s", ids.size(), aumid.c_str());
    for (auto* id : ids)
        CoTaskMemFree(id);
    if (!ok)
        Log(L"tasks: opening files with %s failed", aumid.c_str());
    return ok;
}

bool SendTaskSysCommand(HWND h, WPARAM command)
{
    DWORD_PTR ignored = 0;
    if (IsHungAppWindow(h)) {
        ShowWindowAsync(h, command == SC_RESTORE ? SW_RESTORE : SW_MINIMIZE);
        return true;
    }
    const bool sent = SendMessageTimeoutW(h, WM_SYSCOMMAND, command, 0, SMTO_ABORTIFHUNG, 500, &ignored) != 0;
    if (command == SC_MINIMIZE && ShouldFallbackMinimizeAfterSysCommand(sent, IsWindow(h) != FALSE, IsWindowVisible(h) != FALSE, IsIconic(h) != FALSE,
                                                                        IsWindowEnabled(h) != FALSE, GetLastActivePopup(h) == h)) {
        Log(L"tasks: SC_MINIMIZE had no effect on %p (sent=%d); falling back to SW_MINIMIZE", h, sent ? 1 : 0);
        ShowWindowAsync(h, SW_MINIMIZE);
        return true;
    }
    return false;
}

namespace {

void RestoreOffscreenWindowIfNeeded(HWND h)
{
    RECT wr{};
    if (!GetWindowRect(h, &wr) || MonitorFromRect(&wr, MONITOR_DEFAULTTONULL) != nullptr)
        return;
    WINDOWPLACEMENT wp{sizeof(wp)};
    if (!GetWindowPlacement(h, &wp))
        return;
    if (wp.showCmd == SW_SHOWMINIMIZED || wp.showCmd == SW_MINIMIZE) {
        if (IsWindowEnabled(h))
            SendTaskSysCommand(h, SC_RESTORE);
        else
            ShowWindowAsync(h, SW_RESTORE);
        if (!GetWindowRect(h, &wr) || MonitorFromRect(&wr, MONITOR_DEFAULTTONULL) != nullptr)
            return;
        if (!GetWindowPlacement(h, &wp))
            return;
    }
    std::vector<MonitorBounds> monitors;
    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR hm, HDC, LPRECT, LPARAM data) -> BOOL {
            MONITORINFO mi{sizeof(mi)};
            if (GetMonitorInfoW(hm, &mi))
                reinterpret_cast<std::vector<MonitorBounds>*>(data)->push_back({mi.rcMonitor, mi.rcWork});
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&monitors));
    MONITORINFO primaryInfo{sizeof(primaryInfo)};
    if (!GetMonitorInfoW(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY), &primaryInfo))
        return;
    const OffscreenRestorePlan plan = ComputeOffscreenRestorePlan(wr, wp.rcNormalPosition, wp.flags, monitors, {primaryInfo.rcMonitor, primaryInfo.rcWork});
    if (!plan.shouldRestore)
        return;
    wp.flags |= WPF_ASYNCWINDOWPLACEMENT;
    wp.showCmd = plan.showCmd;
    wp.rcNormalPosition = plan.workspaceRect;
    if (!SetWindowPlacement(h, &wp)) {
        const DWORD err = GetLastError();
        static std::unordered_set<HWND> loggedFailed;
        if (loggedFailed.size() >= 64)
            loggedFailed.clear();
        if (loggedFailed.insert(h).second)
            Log(L"tasks: SetWindowPlacement failed for off-screen window 0x%p (%lu)", static_cast<void*>(h), err);
    }
    if (GetWindowRect(h, &wr) && MonitorFromRect(&wr, MONITOR_DEFAULTTONULL) == nullptr)
        ShowWindowAsync(h, SW_RESTORE);
}

} // namespace

void RaiseTaskWindow(HWND h, HWND ui, UINT restoreMsg, const std::function<void(HWND)>& deferActivate, const std::function<bool(HWND)>& isPending)
{
    const bool onUi = ui && GetWindowThreadProcessId(ui, nullptr) == GetCurrentThreadId();
    if (IsIconic(h)) {
        if (onUi && isPending && isPending(h)) {
            if (deferActivate)
                deferActivate(h);
            return;
        }
        const bool enabled = IsWindowEnabled(h) != FALSE;
        bool restoreToMaximized = false;
        if (!enabled) {
            WINDOWPLACEMENT wp{sizeof(wp)};
            restoreToMaximized = GetWindowPlacement(h, &wp) && (wp.flags & WPF_RESTORETOMAXIMIZED) != 0;
        }
        switch (DecideWindowRestoreMethod(true, enabled, IsHungAppWindow(h) != FALSE, restoreToMaximized)) {
        case WindowRestoreMethod::None: break;
        case WindowRestoreMethod::SysCommand: SendTaskSysCommand(h, SC_RESTORE); break;
        case WindowRestoreMethod::AsyncRestore: ShowWindowAsync(h, SW_RESTORE); break;
        case WindowRestoreMethod::AsyncShowMaximized: ShowWindowAsync(h, SW_SHOWMAXIMIZED); break;
        }
        // Not up yet, or up but not yet back in its place (Settling): brought to front once it is.
        RECT now{};
        if (IsIconic(h) || (GetWindowRect(h, &now) && AtMinimizedSpot(now))) {
            if (onUi) {
                if (deferActivate)
                    deferActivate(h);
            } else if (ui && restoreMsg) {
                PostMessageW(ui, restoreMsg, 0, reinterpret_cast<LPARAM>(h));
            }
            return;
        }
    }
    RestoreOffscreenWindowIfNeeded(h);
    const bool ownerEnabled = IsWindowEnabled(h) != FALSE;
    auto candidate = [](HWND w) -> ActivationCandidate { return {w, w && IsWindowVisible(w) != FALSE, w && IsWindowEnabled(w) != FALSE}; };
    const HWND enabledPopup = ownerEnabled ? nullptr : GetWindow(h, GW_ENABLEDPOPUP);
    const HWND target = SelectActivationTarget(h, ownerEnabled, candidate(enabledPopup), candidate(GetLastActivePopup(h)));
    auto isFront = [&] {
        HWND fg = GetForegroundWindow();
        return fg == target || fg == h || (fg && GetAncestor(fg, GA_ROOTOWNER) == h);
    };
    if (isFront() || (SetForegroundWindow(target) && isFront()))
        return;
    static bool logged = false;
    if (!logged) {
        Log(L"tasks: SetForegroundWindow refused, switching with SwitchToThisWindow (logged once)");
        logged = true;
    }
    if (IsWindowVisible(target))
        SwitchToThisWindow(target, TRUE);
}

} // namespace atrium::detail
