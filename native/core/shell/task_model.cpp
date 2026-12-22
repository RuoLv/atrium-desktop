// Task model implementation (D13): EnumWindows + WinEvent hooks on the UI
// thread, AUMID grouping, icons and display names loaded on one worker thread.
//
// Threading: everything except the icon worker's shared state is touched by the
// UI thread only. The worker never touches model state; it publishes results
// under its mutex and posts a registered message to the UI window.

#include "shell/task_model_impl.h"
#include "shell/app_processes.h"
#include "shell/task_rules.h"

#include "log.h"
#include "win32_path.h"

#include <windows.h>
#include <objbase.h>

#include <winrt/base.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace atrium {

namespace {

constexpr UINT_PTR kTimerId = 0xA701;     // >= 0xA700: clear of the host's own timers
constexpr UINT_PTR kRestoreTimerId = 0xA702;
constexpr UINT kCoalesceMs = 30;

bool Same(const TaskItem& a, const TaskItem& b)
{
    return a.key == b.key && a.name == b.name && a.pinned == b.pinned && a.pinIndex == b.pinIndex && a.windows == b.windows && a.active == b.active &&
           a.attention == b.attention && a.flashing == b.flashing && a.badge == b.badge && a.iconVersion == b.iconVersion && a.pid == b.pid &&
           a.running == b.running;
}

bool IsPinMultiInstance(const detail::TaskPin& p)
{
    return IsMultiInstanceMessenger(p.key) || IsMultiInstanceMessenger(p.exe) || IsMultiInstanceMessenger(p.aumid);
}

bool IsBoundProcessAlive(uint32_t pid, uint64_t created, const std::wstring& expectedExe)
{
    if (pid == 0)
        return false;
    winrt::handle proc(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid));
    if (!proc || WaitForSingleObject(proc.get(), 0) != WAIT_TIMEOUT)
        return false;
    FILETIME c{}, e{}, k{}, u{};
    if (!GetProcessTimes(proc.get(), &c, &e, &k, &u))
        return false;
    const uint64_t actualCreated = (uint64_t(c.dwHighDateTime) << 32) | c.dwLowDateTime;
    if (created != 0 && actualCreated != created)
        return false;
    if (!expectedExe.empty()) {
        const std::wstring actualExe = detail::TaskProcessImagePath(proc.get());
        if (!actualExe.empty() && _wcsicmp(actualExe.c_str(), expectedExe.c_str()) != 0)
            return false;
    }
    return true;
}

bool InfoNeedsReidentify(const detail::TaskWinInfo& wi) { return NeedsTaskReidentify(!wi.aumid.empty(), !wi.exePath.empty()); }

void MergeTaskWinInfo(detail::TaskWinInfo& dst, detail::TaskWinInfo&& next, HWND h)
{
    if (dst.aumid.empty() && !next.aumid.empty())
        dst.aumid = std::move(next.aumid);
    if (dst.exePath.empty() && !next.exePath.empty())
        dst.exePath = std::move(next.exePath);
    if (dst.relaunchCommand.empty() && !next.relaunchCommand.empty())
        dst.relaunchCommand = std::move(next.relaunchCommand);
    if (dst.relaunchIcon.empty() && !next.relaunchIcon.empty())
        dst.relaunchIcon = std::move(next.relaunchIcon);
    if (dst.relaunchName.empty() && !next.relaunchName.empty())
        dst.relaunchName = std::move(next.relaunchName);
    if (dst.launcher.empty() && !next.launcher.empty())
        dst.launcher = std::move(next.launcher);
    if (!dst.created && next.created)
        dst.created = next.created;
    dst.webApp = dst.webApp || next.webApp;
    if (!dst.aumid.empty())
        dst.key = Lower(dst.aumid);
    else if (!dst.exePath.empty())
        dst.key = Lower(dst.exePath);
    else
        dst.key = detail::TaskHwndKey(h);
}

} // namespace

TaskModel::Impl* TaskModel::Impl::g_self = nullptr;

TaskModel::Impl::Impl(HWND window, std::function<void()> changed, std::function<bool(const std::wstring&)> opener)
    : ui(window),
      onChanged(std::move(changed)),
      openExisting(std::move(opener)),
      comOwned(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))),
      shellHookMsg(RegisterWindowMessageW(L"SHELLHOOK")),
      readyMsg(RegisterWindowMessageW(L"Atrium.TaskModel.Ready")),
      restoreMsg(RegisterWindowMessageW(L"Atrium.TaskModel.PendingRestore")),
      shellHooked(RegisterShellHookWindow(window) != FALSE)
{
    g_self = this;
    CoCreateInstance(CLSID_VirtualDesktopManager, nullptr, CLSCTX_ALL, IID_PPV_ARGS(desktops.put()));
    if (!shellHooked)
        Log(L"tasks: RegisterShellHookWindow failed (%lu); no flash notifications", GetLastError());
    iconWorker = std::make_unique<detail::TaskIconWorker>(window, readyMsg);
    fallback = detail::CreateFallbackRunner(window, restoreMsg);
    struct Range {
        DWORD lo, hi;
    };
    const Range ranges[] = {{EVENT_OBJECT_CREATE, EVENT_OBJECT_HIDE},
                            {EVENT_OBJECT_NAMECHANGE, EVENT_OBJECT_NAMECHANGE},
                            {EVENT_OBJECT_CLOAKED, EVENT_OBJECT_UNCLOAKED},
                            {EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND},
                            {EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND}};
    for (const Range& r : ranges) {
        HWINEVENTHOOK h = SetWinEventHook(r.lo, r.hi, nullptr, &Impl::WinEventProc, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
        if (h)
            hooks.push_back(h);
        else
            Log(L"tasks: SetWinEventHook(0x%X-0x%X) failed (%lu)", r.lo, r.hi, GetLastError());
    }
    Rescan();
    Rebuild();
    ArmTimer(); // catches events that raced the initial scan
}

TaskModel::Impl::~Impl()
{
    for (HWINEVENTHOOK h : hooks)
        UnhookWinEvent(h);
    if (shellHooked)
        DeregisterShellHookWindow(ui);
    if (timerArmed)
        KillTimer(ui, kTimerId);
    if (restoreTimerArmed)
        KillTimer(ui, kRestoreTimerId);
    if (closeTimerArmed)
        KillTimer(ui, kCloseFallbackTimerId);
    if (reidentifyTimerArmed)
        KillTimer(ui, kReidentifyTimerId);
    fallback.reset();
    iconWorker.reset();
    desktops = nullptr;
    if (comOwned)
        CoUninitialize();
    g_self = nullptr;
}

void CALLBACK TaskModel::Impl::WinEventProc(HWINEVENTHOOK, DWORD event, HWND hwnd, LONG idObject, LONG idChild, DWORD, DWORD)
{
    if (!g_self || idObject != OBJID_WINDOW || idChild != CHILDID_SELF || !hwnd)
        return;
    g_self->OnEvent(event, hwnd);
}

void TaskModel::Impl::OnEvent(DWORD event, HWND hwnd)
{
    // HIDE can arrive after the HWND is gone. Notify before filtering non-task windows.
    if (onWindowVisibility && (event == EVENT_OBJECT_HIDE || event == EVENT_OBJECT_DESTROY))
        onWindowVisibility(hwnd, false);
    if (!pendingRestores.empty() && (event == EVENT_SYSTEM_MINIMIZEEND || event == EVENT_SYSTEM_FOREGROUND || event == EVENT_OBJECT_SHOW))
        ProcessPendingRestores();
    if (event == EVENT_SYSTEM_FOREGROUND) {
        NoteForeground(hwnd);
        if (onForeground)
            onForeground(hwnd);
    } else if (event == EVENT_OBJECT_DESTROY) {
        if (!infos.contains(hwnd))
            return; // not something we show
    } else if (GetAncestor(hwnd, GA_PARENT) != GetDesktopWindow()) {
        return; // child window
    }
    if (event == EVENT_OBJECT_SHOW && onWindowVisibility)
        onWindowVisibility(hwnd, true);
    // Explorer can navigate between a folder and Control Panel in the same HWND.
    // The shell updates the title and AppUserModelID without showing a new window.
    bool shellNavigation = false;
    if (event == EVENT_OBJECT_NAMECHANGE && infos.contains(hwnd)) {
        wchar_t cls[32]{};
        shellNavigation = GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) && wcscmp(cls, L"CabinetWClass") == 0;
    }
    if (shellNavigation || event == EVENT_OBJECT_SHOW || event == EVENT_OBJECT_UNCLOAKED || event == EVENT_OBJECT_CREATE)
        infos.erase(hwnd); // identity (AUMID) may have been set meanwhile
    MarkDirty();
}

void TaskModel::Impl::NoteForeground(HWND fg)
{
    if (!fg)
        return;
    HWND root = GetAncestor(fg, GA_ROOTOWNER);
    lastActive[fg] = ++seq;
    attention.erase(fg);
    // The app in front: also a window of it that flashed hidden (in the tray) has been answered.
    DWORD fgPid = 0;
    GetWindowThreadProcessId(fg, &fgPid);
    if (fgPid)
        std::erase_if(attention, [&](HWND h) {
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            return pid == fgPid;
        });
    if (root && root != fg) {
        lastActive[root] = ++seq;
        attention.erase(root);
    }
    lastFg = root ? root : fg;
}

void TaskModel::Impl::MarkDirty()
{
    dirty = true;
    ArmTimer();
}

void TaskModel::Impl::ArmTimer()
{
    if (!timerArmed && SetTimer(ui, kTimerId, kCoalesceMs, nullptr))
        timerArmed = true;
}

bool TaskModel::Impl::HandleMessage(UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_TIMER && wp == kTimerId) {
        KillTimer(ui, kTimerId);
        timerArmed = false;
        Tick();
        return true;
    }
    if (msg == WM_TIMER && wp == kRestoreTimerId) {
        ProcessPendingRestores();
        return true;
    }
    if (msg == WM_TIMER && wp == kCloseFallbackTimerId) {
        ProcessPendingCloses();
        return true;
    }
    if (msg == WM_TIMER && wp == kReidentifyTimerId) {
        KillTimer(ui, kReidentifyTimerId);
        reidentifyTimerArmed = false;
        dirty = true;
        Tick();
        return true;
    }
    if (shellHookMsg && msg == shellHookMsg) {
        OnShellHook(wp, reinterpret_cast<HWND>(lp));
        return true;
    }
    if (readyMsg && msg == readyMsg) {
        OnReady();
        return true;
    }
    if (restoreMsg && msg == restoreMsg) {
        DeferActivate(reinterpret_cast<HWND>(lp));
        return true;
    }
    return false;
}

void TaskModel::Impl::OnShellHook(WPARAM code, HWND hwnd)
{
    if (code == HSHELL_FLASH && hwnd) {
        HWND root = GetAncestor(hwnd, GA_ROOTOWNER);
        root = root ? root : hwnd;
        HWND fg = GetForegroundWindow();
        if (root != fg && root != GetAncestor(fg, GA_ROOTOWNER)) {
            attention.insert(root);
            if (onFlash)
                onFlash(root);
        }
    }
    MarkDirty(); // window created/destroyed/activated/redrawn
}

void TaskModel::Impl::OnReady()
{
    std::vector<std::wstring> doneIcons;
    std::vector<std::pair<std::wstring, std::wstring>> doneNames;
    iconWorker->TakeReady(doneIcons, doneNames);
    bool entryIconsReady = false;
    for (const auto& key : doneIcons)
        if (meta.contains(key)) {
            ++iconVersion[key];
        } else if (entryIconKeys.contains(key)) {
            entryIconsReady = true;
        }
    for (const auto& [key, name] : doneNames)
        if (meta.contains(key))
            names[key] = name;
    if (Rebuild()) {
        notify = true;
        ArmTimer();
    }
    if (entryIconsReady && onEntryIcons)
        onEntryIcons();
}

void TaskModel::Impl::Tick()
{
    bool changed = false;
    if (dirty) {
        dirty = false;
        Rescan();
        changed = Rebuild();
        if (explorerFocus.previous)
            FinishExplorerLaunch();
    }
    if (changed || notify) {
        notify = false;
        if (onChanged)
            onChanged();
    }
}

HWND TaskModel::Impl::ForegroundRoot() const
{
    HWND fg = GetForegroundWindow();
    if (!fg)
        return nullptr;
    HWND root = GetAncestor(fg, GA_ROOTOWNER);
    return root ? root : fg;
}

BOOL CALLBACK TaskModel::Impl::CollectWindow(HWND h, LPARAM lp)
{
    reinterpret_cast<std::vector<HWND>*>(lp)->push_back(h);
    return TRUE;
}

void TaskModel::Impl::Rescan()
{
    std::vector<HWND> all;
    EnumWindows(&Impl::CollectWindow, reinterpret_cast<LPARAM>(&all));
    scan.clear();
    std::unordered_set<HWND> seen;
    const ULONGLONG nowMs = GetTickCount64();
    int z = 0;
    for (HWND h : all) {
        ++z;
        DWORD pid = 0;
        wchar_t cls[256] = {};
        std::wstring title;
        auto it = infos.find(h);
        const DWORD previousPid = it == infos.end() ? 0 : it->second.pid;
        if (!detail::IsTaskAppWindow(h, previousPid, desktops.get(), pid, cls, ARRAYSIZE(cls), title))
            continue;
        if (it == infos.end() || it->second.pid != pid) {
            it = infos.insert_or_assign(h, detail::ComputeTaskWinInfo(h, pid, cls)).first;
            if (InfoNeedsReidentify(it->second))
                reidentify[h].ScheduleInitial(nowMs);
            else
                reidentify.erase(h);
        } else if (auto rt = reidentify.find(h); rt != reidentify.end() && rt->second.Due(nowMs)) {
            MergeTaskWinInfo(it->second, detail::ComputeTaskWinInfo(h, pid, cls), h);
            if (!InfoNeedsReidentify(it->second))
                reidentify.erase(rt);
            else
                rt->second.RecordRetryFailure(nowMs);
        }
        seen.insert(h);
        scan.push_back(TaskScanRec{h, z, std::move(title), it->second});
    }
    std::erase_if(infos, [&](const auto& kv) { return !seen.contains(kv.first); });
    std::erase_if(reidentify, [&](const auto& kv) { return !seen.contains(kv.first); });
    ULONGLONG earliestRetryMs = 0;
    for (const auto& entry : reidentify) {
        const TaskReidentifyPolicy& state = entry.second;
        if (!state.exhausted && (!earliestRetryMs || state.nextRetryMs < earliestRetryMs))
            earliestRetryMs = state.nextRetryMs;
    }
    if (earliestRetryMs && ui) {
        const UINT delay = earliestRetryMs <= nowMs ? 16 : static_cast<UINT>(std::min<ULONGLONG>(earliestRetryMs - nowMs, 60000));
        reidentifyTimerArmed = SetTimer(ui, kReidentifyTimerId, delay, nullptr) != 0;
    } else if (reidentifyTimerArmed) {
        KillTimer(ui, kReidentifyTimerId);
        reidentifyTimerArmed = false;
    }
    std::erase_if(lastActive, [](const auto& kv) { return !IsWindow(kv.first); });
    std::erase_if(attention, [](HWND h) { return !IsWindow(h); });
    // Foreground changes normally arrive as events; this covers a missed one.
    HWND fg = ForegroundRoot();
    if (fg && fg != lastFg)
        NoteForeground(fg);
}

// Pin that a window with this identity belongs to, or -1.
int TaskModel::Impl::MatchPin(const detail::TaskWinInfo& info) const
{
    auto it = pinByKey.find(info.key);
    if (it != pinByKey.end())
        return static_cast<int>(it->second);
    // Desktop launchers can give the actual window a different identity or executable.
    // Exact AUMIDs still win; an executable shared by several pins is ambiguous. A web app
    // is not its browser.
    if (!info.exePath.empty() && !info.webApp) {
        auto jt = pinByTarget.find(Lower(info.exePath));
        if (jt != pinByTarget.end() && jt->second < pins.size()) {
            // Control Panel and folders share explorer.exe. A path-only pin has no AUMID
            // and is not marked plainExplorer, but must not absorb a Control Panel window.
            const auto& pin = pins[jt->second];
            if (!info.aumid.empty() && (pin.plainExplorer || info.key == L"microsoft.windows.controlpanel" || pin.key == L"microsoft.windows.controlpanel"))
                return -1;
            return static_cast<int>(jt->second);
        }
    }
    // A window without an identity of its own, of a program its pinned launcher started.
    if (!info.launcher.empty()) {
        auto jt = pinByTarget.find(Lower(info.launcher));
        if (jt != pinByTarget.end() && jt->second < pins.size())
            return static_cast<int>(jt->second);
    }
    // Versioned subfolder executables opened directly (e.g. WPS opening a .docx bypasses ksolaunch.exe).
    if (!info.exePath.empty() && !info.webApp) {
        int matched = -1;
        for (size_t i = 0; i < pins.size(); ++i) {
            if (pins[i].specific)
                continue;
            if (PinMatchesSubdirLauncherExe(pins[i].exe, info.exePath) || PinMatchesSubdirLauncherExe(pins[i].target, info.exePath)) {
                if (matched >= 0)
                    return -1; // ambiguous across multiple pins
                matched = static_cast<int>(i);
            }
        }
        if (matched >= 0)
            return matched;
    }
    return -1;
}

void TaskModel::Impl::BindPinnedInstances()
{
    std::vector<bool> isMulti(pins.size(), false);
    for (size_t i = 0; i < pins.size(); ++i)
        isMulti[i] = IsPinMultiInstance(pins[i]);
    std::vector<PinBindCandidate> candidates;
    candidates.reserve(scan.size());
    for (const TaskScanRec& r : scan) {
        if (r.info.pid == 0)
            continue;
        const int pin = MatchPin(r.info);
        if (pin >= 0 && isMulti[static_cast<size_t>(pin)])
            candidates.push_back({pin, r.info.pid, r.info.created});
    }
    AssignMultiInstancePinSlots(isMulti, candidates, pinBoundPid, pinBoundCreated,
                                [&](size_t idx, uint32_t pid, uint64_t created) { return IsBoundProcessAlive(pid, created, pins[idx].exe); });
}

void TaskModel::Impl::ApplyHiddenAttention(std::vector<TaskItem>& out, const std::unordered_map<std::wstring, TaskMeta>& newMeta) const
{
    for (HWND h : attention) {
        if (std::ranges::any_of(scan, [&](const TaskScanRec& r) { return r.hwnd == h; }))
            continue;
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        const std::wstring exe = BestEffortProcessImagePath(pid);
        if (exe.empty())
            continue;
        const bool multi = IsMultiInstanceMessenger(exe);
        bool matchedByPid = false;
        if (pid != 0) {
            for (TaskItem& t : out) {
                const TaskMeta& m = newMeta.at(t.key);
                const uint32_t itemPid = t.pid ? t.pid : m.pid;
                if (itemPid == pid && !m.source.exePath.empty() && _wcsicmp(m.source.exePath.c_str(), exe.c_str()) == 0) {
                    t.attention = true;
                    matchedByPid = true;
                    break;
                }
            }
        }
        if (matchedByPid)
            continue;
        for (TaskItem& t : out) {
            const TaskMeta& m = newMeta.at(t.key);
            const uint32_t itemPid = t.pid ? t.pid : m.pid;
            if (multi && pid != 0 && itemPid != 0 && itemPid != pid)
                continue;
            if (!m.source.exePath.empty() && _wcsicmp(m.source.exePath.c_str(), exe.c_str()) == 0) {
                t.attention = true;
                break;
            }
        }
    }
}

bool TaskModel::Impl::HasTrayIcon(const TaskItem& item, const TaskMeta& task) const
{
    if (trayApps.empty())
        return false;
    const detail::TaskPin* pin =
        item.pinned && item.pinIndex >= 0 && static_cast<size_t>(item.pinIndex) < pins.size() ? &pins[static_cast<size_t>(item.pinIndex)] : nullptr;

    std::vector<std::wstring> exes;
    auto addExe = [&](const std::wstring& path) {
        if (path.empty())
            return;
        std::wstring folded = FoldCase(path);
        if (std::ranges::find(exes, folded) == exes.end())
            exes.push_back(std::move(folded));
    };
    addExe(task.source.exePath);
    if (pin) {
        addExe(pin->exe);
        addExe(pin->target);
    }
    for (const AppProcessIdentity& target : task.processTargets)
        addExe(target.exePath);

    std::wstring family = ExtractPackageFamilyName(task.source.aumid);
    if (family.empty()) {
        for (const std::wstring& exe : exes) {
            family = ExtractPackageFamilyName(exe);
            if (!family.empty())
                break;
        }
    }
    if (!family.empty() && trayFamilies.contains(family))
        return true;
    // A specific pin (web app, browser profile) is not the browser's own tray icon.
    if (pin && pin->specific)
        return false;
    for (const std::wstring& exe : exes)
        if (trayExes.contains(exe))
            return true;
    if (!pin)
        return false;
    return std::ranges::any_of(trayApps, [&](const TaskTrayApp& tray) {
        return !tray.exe.empty() && (PinMatchesSubdirLauncherExe(pin->exe, tray.exe) || PinMatchesSubdirLauncherExe(pin->target, tray.exe));
    });
}

void TaskModel::Impl::FinalizeItemMetadata(std::vector<TaskItem>& result, const std::unordered_map<std::wstring, TaskMeta>& newMeta,
                                           const std::unordered_map<std::wstring, std::wstring>& firstTitle)
{
    for (TaskItem& t : result) {
        const TaskMeta& m = newMeta.at(t.key);
        if (!t.pinned)
            t.multipleWindows = !m.webApp && AllowsMultipleWindows(PinnedApp{t.name, m.source.exePath, {}, m.source.aumid});
        if (t.name.empty()) {
            auto n = names.find(t.key);
            if (n != names.end()) {
                t.name = n->second;
            } else {
                t.name = !m.source.relaunchName.empty() ? m.source.relaunchName :
                         !m.source.exePath.empty()      ? FileStem(m.source.exePath) :
                         !m.source.pinPath.empty()      ? FileStem(m.source.pinPath) :
                                                          firstTitle.at(t.key);
                if (t.name.empty())
                    t.name = m.source.aumid;
            }
        }
        auto v = iconVersion.find(t.key);
        t.iconVersion = v == iconVersion.end() ? 0 : v->second;
        t.running = !t.windows.empty() || HasTrayIcon(t, m);
        const bool pinNamed = t.pinned && !pins[static_cast<size_t>(t.pinIndex)].app.name.empty();
        if (!pinNamed && !names.contains(t.key) && (!m.source.aumid.empty() || !m.source.exePath.empty()) && namesRequested.insert(t.key).second)
            iconWorker->RequestName(t.key, m.source);
    }
}

void TaskModel::Impl::SeedPinnedItems(std::vector<TaskItem>& out, std::unordered_map<std::wstring, TaskMeta>& newMeta,
                                      std::unordered_map<std::wstring, size_t>& at) const
{
    for (size_t i = 0; i < pins.size(); ++i) {
        const detail::TaskPin& p = pins[i];
        const uint32_t boundPid = i < pinBoundPid.size() ? pinBoundPid[i] : 0;
        const uint64_t boundCreated = i < pinBoundCreated.size() ? pinBoundCreated[i] : 0;
        TaskItem t;
        t.key = p.key;
        t.name = p.app.name;
        t.pinned = true;
        t.pinIndex = static_cast<int>(i);
        t.multipleWindows = p.multipleWindows;
        t.pid = boundPid;
        at[p.key] = out.size();
        out.push_back(std::move(t));
        TaskMeta& m = newMeta[p.key];
        m.webApp = p.webApp;
        m.pid = boundPid;
        m.source.aumid = p.aumid;
        m.source.pinPath = p.app.path;
        m.source.exePath = p.exe;
        m.source.webApp = p.webApp;
        m.source.installedWebApp = p.installedWebApp;
        if (boundPid != 0 && (!p.exe.empty() || !p.aumid.empty()))
            m.processTargets.push_back({p.exe, p.aumid, boundPid, boundCreated});
    }
}

// Most recently active first; never-activated windows keep z-order.
std::vector<const TaskScanRec*> TaskModel::Impl::SortScanByActivity() const
{
    std::vector<const TaskScanRec*> sorted;
    sorted.reserve(scan.size());
    for (const TaskScanRec& r : scan)
        sorted.push_back(&r);
    auto activity = [&](HWND h) {
        auto it = lastActive.find(h);
        return it == lastActive.end() ? uint64_t(0) : it->second;
    };
    std::ranges::stable_sort(sorted, [&](const TaskScanRec* a, const TaskScanRec* b) {
        const uint64_t x = activity(a->hwnd), y = activity(b->hwnd);
        return x != y ? x > y : a->z < b->z;
    });
    return sorted;
}

namespace {

void FillTaskMetaFromRecord(TaskMeta& m, const std::wstring& key, const TaskScanRec& r)
{
    if (m.pid == 0 && r.info.pid != 0)
        m.pid = r.info.pid;
    if (r.info.webApp) {
        m.webApp = true;
        m.source.webApp = true;
    }
    if (IsInstalledWebApp(r.info.aumid, r.info.relaunchCommand))
        m.source.installedWebApp = true;
    if (m.source.exePath.empty() ||
        (m.source.exePath != r.info.exePath && !VersionedAppRoot(m.source.exePath).empty() && PinMatchesSubdirLauncherExe(m.source.exePath, r.info.exePath)))
        m.source.exePath = r.info.exePath;
    const bool pinned = UsePinnedIdentity(m.source.pinPath, m.source.webApp);
    if (!pinned && m.source.aumid.empty())
        m.source.aumid = r.info.aumid;
    if (m.relaunchCommand.empty() && !r.info.relaunchCommand.empty())
        m.relaunchCommand = r.info.relaunchCommand;
    if (!pinned && m.source.relaunchIcon.empty() && !r.info.relaunchIcon.empty())
        m.source.relaunchIcon = r.info.relaunchIcon;
    if (m.source.relaunchName.empty() && !r.info.relaunchName.empty())
        m.source.relaunchName = r.info.relaunchName;
    m.source.windows.push_back({r.hwnd, r.info.pid});
    const uint32_t targetPid = IsMultiInstanceMessenger(key) || IsMultiInstanceMessenger(r.info.exePath) ? r.info.pid : 0;
    const uint64_t targetCreated = targetPid ? r.info.created : 0;
    if (std::ranges::none_of(m.processTargets, [&](const AppProcessIdentity& target) {
            return target.exePath == r.info.exePath && target.aumid == r.info.aumid && target.pid == targetPid;
        }))
        m.processTargets.push_back({r.info.exePath, r.info.aumid, targetPid, targetCreated});
}

} // namespace

void TaskModel::Impl::RecordWindowInGroup(const TaskScanRec& r, size_t pinCount, HWND fg, std::vector<TaskItem>& out,
                                          std::unordered_map<std::wstring, TaskMeta>& newMeta, std::unordered_map<std::wstring, size_t>& at,
                                          std::unordered_map<std::wstring, ULONGLONG>& firstSeen, std::unordered_map<std::wstring, std::wstring>& firstTitle,
                                          std::unordered_set<std::wstring>& running) const
{
    const int pin = MatchPin(r.info);
    std::wstring key = InstanceTaskKey(r.info.key, r.info.pid);
    if (pin >= 0) {
        const size_t pinIdx = static_cast<size_t>(pin);
        const uint32_t boundPid = pinIdx < pinBoundPid.size() ? pinBoundPid[pinIdx] : 0;
        if ((!IsPinMultiInstance(pins[pinIdx]) && !IsMultiInstanceMessenger(r.info.key)) || (r.info.pid != 0 && r.info.pid == boundPid))
            key = pins[pinIdx].key;
    }
    auto it = at.find(key);
    if (it == at.end()) {
        TaskItem t;
        t.key = key;
        it = at.emplace(key, out.size()).first;
        out.push_back(std::move(t));
        firstTitle[key] = r.title;
    }
    TaskItem& t = out[it->second];
    t.windows.push_back(r.hwnd);
    if (t.pid == 0 && r.info.pid != 0)
        t.pid = r.info.pid;
    if (fg && (r.hwnd == fg || GetAncestor(r.hwnd, GA_ROOTOWNER) == fg))
        t.active = true;
    if (attention.contains(r.hwnd))
        t.attention = true, t.flashing.push_back(r.hwnd);
    t.badge = std::max(t.badge, ParseTitleBadge(r.title, r.info.webApp, r.info.exePath, r.info.aumid));
    FillTaskMetaFromRecord(newMeta[key], key, r);
    if (it->second >= pinCount) {
        running.insert(key);
        auto f = firstSeen.find(key);
        if (f == firstSeen.end() || (r.info.created && r.info.created < f->second))
            firstSeen[key] = r.info.created;
    }
}

// A shortcut may point to a launcher; retain the actual app identity after it hides.
void TaskModel::Impl::RetainHiddenProcessTargets(std::unordered_map<std::wstring, TaskMeta>& newMeta) const
{
    for (auto& [key, value] : newMeta) {
        const auto previous = meta.find(key);
        if (value.processTargets.empty() && !IsMultiInstanceMessenger(key) && !IsMultiInstanceMessenger(value.source.exePath) && previous != meta.end())
            value.processTargets = previous->second.processTargets;
    }
}

// Unpinned groups: keep first-seen order, append new ones by process start.
std::vector<TaskItem> TaskModel::Impl::AssembleOrderedItems(std::vector<TaskItem>& out, std::unordered_map<std::wstring, size_t>& at,
                                                            const std::unordered_set<std::wstring>& running,
                                                            std::unordered_map<std::wstring, ULONGLONG>& firstSeen, size_t pinCount)
{
    std::erase_if(order, [&](const std::wstring& k) { return !running.contains(k); });
    std::vector<std::wstring> fresh;
    for (const auto& k : running)
        if (std::ranges::find(order, k) == order.end())
            fresh.push_back(k);
    std::ranges::sort(fresh, [&](const std::wstring& a, const std::wstring& b) { return firstSeen[a] != firstSeen[b] ? firstSeen[a] < firstSeen[b] : a < b; });
    order.insert(order.end(), fresh.begin(), fresh.end());

    std::vector<TaskItem> result(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(pinCount));
    for (const auto& k : order)
        result.push_back(std::move(out[at[k]]));
    return result;
}

bool TaskModel::Impl::CommitRebuildResult(std::vector<TaskItem> result)
{
    std::vector<HWND> newIconic;
    for (const TaskItem& t : result)
        for (HWND h : t.windows)
            if (IsIconic(h))
                newIconic.push_back(h);
    const bool iconicChanged = IconicSetChanged(lastIconic, newIconic);
    lastIconic = std::move(newIconic);

    bool changed = iconicChanged || result.size() != items.size();
    for (size_t i = 0; !changed && i < result.size(); ++i)
        changed = !Same(result[i], items[i]);
    items = std::move(result);
    std::erase_if(names, [&](const auto& entry) { return !meta.contains(entry.first); });
    std::erase_if(namesRequested, [&](const auto& key) { return !meta.contains(key); });
    std::erase_if(iconVersion, [&](const auto& entry) { return !meta.contains(entry.first); });

    std::unordered_set<std::wstring> liveKeys;
    liveKeys.reserve(meta.size());
    for (const auto& [key, value] : meta)
        liveKeys.insert(key);
    iconWorker->SyncLiveKeys(liveKeys);
    return changed;
}

// Recomputes `items`/`meta` from `scan` and the pins; true if `items` changed.
bool TaskModel::Impl::Rebuild()
{
    std::vector<TaskItem> out;
    std::unordered_map<std::wstring, TaskMeta> newMeta;
    std::unordered_map<std::wstring, size_t> at;
    std::unordered_map<std::wstring, ULONGLONG> firstSeen;
    std::unordered_map<std::wstring, std::wstring> firstTitle;

    BindPinnedInstances();
    SeedPinnedItems(out, newMeta, at);
    const size_t pinCount = out.size();

    const std::vector<const TaskScanRec*> sorted = SortScanByActivity();
    const HWND fg = ForegroundRoot();
    std::unordered_set<std::wstring> running;
    for (const TaskScanRec* r : sorted)
        RecordWindowInGroup(*r, pinCount, fg, out, newMeta, at, firstSeen, firstTitle, running);

    ApplyHiddenAttention(out, newMeta);
    RetainHiddenProcessTargets(newMeta);

    std::vector<TaskItem> result = AssembleOrderedItems(out, at, running, firstSeen, pinCount);
    for (const auto& [key, nextMeta] : newMeta) {
        if (const auto prev = meta.find(key); prev != meta.end() && prev->second.source.Signature() != nextMeta.source.Signature())
            ++iconVersion[key];
    }
    FinalizeItemMetadata(result, newMeta, firstTitle);
    meta = std::move(newMeta);
    return CommitRebuildResult(std::move(result));
}

const TaskItem* TaskModel::Impl::Find(const std::wstring& key) const
{
    for (const TaskItem& t : items)
        if (t.key == key)
            return &t;
    return nullptr;
}

std::vector<TaskItem> TaskModel::Impl::Snapshot(bool all) const
{
    if (showRunning || all)
        return items;
    std::vector<TaskItem> out;
    for (const TaskItem& t : items)
        if (t.pinned)
            out.push_back(t);
    return out;
}

void TaskModel::Impl::SetPins(const std::vector<PinnedApp>& list)
{
    bool same = list.size() == pins.size();
    for (size_t i = 0; same && i < list.size(); ++i)
        same = list[i] == pins[i].app;
    if (same)
        return;
    std::unordered_map<std::wstring, std::pair<uint32_t, uint64_t>> prevBound;
    for (size_t i = 0; i < pins.size() && i < pinBoundPid.size(); ++i)
        if (pinBoundPid[i] != 0)
            prevBound.try_emplace(pins[i].key, pinBoundPid[i], i < pinBoundCreated.size() ? pinBoundCreated[i] : 0ULL);
    pins.clear();
    pinBoundPid.clear();
    pinBoundCreated.clear();
    pinByKey.clear();
    pinByTarget.clear();
    for (const PinnedApp& app : list) {
        detail::TaskPin p = detail::ResolveTaskPin(app);
        if (pinByKey.contains(p.key))
            p.key += L"#" + std::to_wstring(pins.size()); // duplicate pin: shown, never matched
        else
            pinByKey[p.key] = pins.size();
        auto addTarget = [&](const std::wstring& target) {
            if (target.empty())
                return;
            auto [it, added] = pinByTarget.emplace(target, pins.size());
            if (!added && it->second != pins.size())
                it->second = size_t(-1);
        };
        // A browser profile's or web app's shortcut keeps its explicit identity; the browser's
        // own pin takes its other windows, whichever profile (#52).
        if (!p.specific) {
            addTarget(p.target);
            addTarget(Lower(p.exe));
        }
        uint32_t restoredPid = 0;
        uint64_t restoredCreated = 0;
        if (auto found = prevBound.find(p.key); found != prevBound.end()) {
            restoredPid = found->second.first;
            restoredCreated = found->second.second;
            prevBound.erase(found);
        }
        pinBoundPid.push_back(restoredPid);
        pinBoundCreated.push_back(restoredCreated);
        pins.push_back(std::move(p));
    }
    if (Rebuild()) {
        notify = true;
        ArmTimer();
    }
}

void TaskModel::Impl::SetShowRunning(bool show)
{
    if (show == showRunning)
        return;
    showRunning = show;
    notify = true;
    ArmTimer();
}

void TaskModel::Impl::SetTrayApps(std::vector<TaskTrayApp> apps)
{
    for (TaskTrayApp& app : apps) {
        app.exe = FoldCase(app.exe);
        app.packageFamily = FoldCase(app.packageFamily);
    }
    std::ranges::sort(apps, [](const TaskTrayApp& a, const TaskTrayApp& b) { return a.exe != b.exe ? a.exe < b.exe : a.packageFamily < b.packageFamily; });
    apps.erase(std::ranges::unique(apps).begin(), apps.end());
    if (apps == trayApps)
        return;
    trayApps = std::move(apps);
    trayExes.clear(), trayFamilies.clear();
    for (const TaskTrayApp& app : trayApps) {
        if (!app.exe.empty())
            trayExes.insert(app.exe);
        if (!app.packageFamily.empty())
            trayFamilies.insert(app.packageFamily);
    }
    if (Rebuild()) {
        notify = true;
        ArmTimer();
    }
}

IconImage TaskModel::Impl::Icon(const std::wstring& key, int px) const
{
    auto mit = meta.find(key);
    if (mit == meta.end())
        return {};
    std::wstring name;
    if (const TaskItem* item = Find(key))
        name = item->name;
    return iconWorker->GetOrRequest(key, px, mit->second.source, name);
}

IconImage TaskModel::Impl::EntryIcon(const std::wstring& key, IconPackSlot slot, int px)
{
    entryIconKeys.insert(key);
    return iconWorker->GetOrRequestSlot(key, px, slot);
}

void TaskModel::Impl::SetOnEntryIconsChanged(std::function<void()> callback) { onEntryIcons = std::move(callback); }

void TaskModel::Impl::SetIconPack(std::shared_ptr<IconPack> pack)
{
    if (iconWorker)
        iconWorker->SetIconPack(std::move(pack));
}

void TaskModel::Impl::ReloadIcons()
{
    if (meta.empty())
        return;
    for (const auto& [key, entry] : meta)
        ++iconVersion[key];
    MarkDirty(); // the next Tick rebuilds the items with the new versions
}

TaskModel::TaskModel(HWND uiWindow, std::function<void()> onChanged, const std::function<bool(const std::wstring&)>& openExisting)
    : impl_(std::make_unique<Impl>(uiWindow, std::move(onChanged), openExisting))
{
}

TaskModel::~TaskModel() = default;

std::vector<TaskItem> TaskModel::Snapshot(bool all) const { return impl_->Snapshot(all); }

void TaskModel::SetPins(const std::vector<PinnedApp>& pins) { impl_->SetPins(pins); }

void TaskModel::SetShowRunning(bool show) { impl_->SetShowRunning(show); }

void TaskModel::SetTrayApps(std::vector<TaskTrayApp> apps) { impl_->SetTrayApps(std::move(apps)); }
void TaskModel::SetIconPack(std::shared_ptr<IconPack> pack) { impl_->SetIconPack(std::move(pack)); }

void TaskModel::ReloadIcons() { impl_->ReloadIcons(); }

void TaskModel::SetOnFlash(std::function<void(HWND)> onFlash) { impl_->onFlash = std::move(onFlash); }

void TaskModel::SetOnForeground(std::function<void(HWND)> onForeground) { impl_->onForeground = std::move(onForeground); }
void TaskModel::SetOnWindowVisibility(std::function<void(HWND, bool)> callback) { impl_->onWindowVisibility = std::move(callback); }

IconImage TaskModel::Icon(const std::wstring& key, int sizePx) { return impl_->Icon(key, sizePx); }

IconImage TaskModel::EntryIcon(const std::wstring& key, IconPackSlot slot, int sizePx) { return impl_->EntryIcon(key, slot, sizePx); }

void TaskModel::SetOnEntryIconsChanged(std::function<void()> onChanged) { impl_->SetOnEntryIconsChanged(std::move(onChanged)); }

void TaskModel::Activate(const std::wstring& key, HMONITOR monitor) { impl_->Activate(key, monitor); }

void TaskModel::Launch(const std::wstring& key, bool newWindow) { impl_->Launch(key, newWindow); }

bool TaskModel::CanTerminate(const std::wstring& key) const { return std::ranges::any_of(impl_->TerminationTargets(key), CanTerminateApp); }

void TaskModel::Terminate(const std::wstring& key)
{
    TerminateAppProcesses(impl_->TerminationTargets(key));
    impl_->MarkDirty();
}

PinnedApp TaskModel::PinFor(const std::wstring& key) const { return impl_->PinFor(key); }

bool TaskModel::Show(const std::wstring& key, DWORD pid) { return impl_->Show(key, pid); }

void TaskModel::MoveRunning(const std::wstring& key, int toIndex) { impl_->MoveRunning(key, toIndex); }

bool TaskModel::CanOpenFiles(const std::wstring& key) const { return !impl_->DesktopExe(key).empty() || !impl_->Aumid(key).empty(); }

bool TaskModel::OpenFiles(const std::wstring& key, const std::vector<std::wstring>& files) { return impl_->OpenFiles(key, files); }

std::wstring TaskModel::PinTarget(const std::wstring& key) const { return impl_->PinTarget(key); }

std::wstring TaskModel::FileLocation(const std::wstring& key) const { return impl_->DesktopExe(key); }

void TaskModel::OnCatalogLoaded() { impl_->iconWorker->RetryFailedIcons(); }

bool TaskModel::HandleMessage(UINT msg, WPARAM wp, LPARAM lp) { return impl_->HandleMessage(msg, wp, lp); }

} // namespace atrium
