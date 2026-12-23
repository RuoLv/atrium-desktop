// Tray snapshots and actions; evidence contracts: docs/TRAY.md.
#pragma once

#include <windows.h>
#include <unknwn.h>

#include "icon_image.h"
#include "log.h"
#include "pinned_app.h"
#include "shell/desktop_agent_client.h"
#include "shell/process_integrity.h"
#include "shell/tray_click.h"
#include "shell/tray_host.h"
#include "shell/tray_image.h"
#include "shell/tray_match.h"
#include "shell/tray_pointer.h"
#include "shell/tray_target.h"
#include "win32_path.h"

#include <winrt/base.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

struct IUIAutomation;

namespace atrium {

struct TrayIcon {
    std::wstring tip;      // the tooltip; may span lines
    std::wstring exe;      // the program it belongs to, when recognised
    std::shared_ptr<const IconImage> image; // null when unknown
    uint64_t imageVersion = 0; // renderer cache identity; allocator addresses can be reused
    // A one-shade glyph (white or black, as many tray icons are drawn for the taskbar's theme)
    // redrawn in the other ink: for bright glass (`inkedOnLight`) or dark. Null for coloured icons.
    std::shared_ptr<const IconImage> inked;
    bool inkedOnLight = false;
    bool promoted = false; // on the system taskbar rather than in its overflow
    int index = 0;         // position among the icons of the same place
    std::vector<int> runtimeId; // UIA identity, never an ordinal click target
    tray::ShellSession shell; // PID + process creation time + taskbar HWND
    std::wstring matchMethod;
    bool fromRecord = false;
    std::wstring recordId; // stable Windows identity, also before the overflow UI exists
    std::wstring hostKey;  // an icon the tray host received (TrayHost); empty: read from Explorer
    DWORD pid = 0;         // its window's process (hosted)
    bool appTooltip = false; // a version 4 app drawing its own tooltip (NIN_POPUPOPEN): no standard one
    bool flashing = false;   // its icon flashes (hosted): a message waiting
    size_t order = SIZE_MAX; // place in Windows' own order of the tray icons (UIOrderList), if known
    int exeOrdinal = -1;     // position among icons of the same program
    std::optional<tray::TargetKey> explorerTarget; // strict 1-to-1 Explorer binding for hosted fallback
    std::wstring packageFamily;                    // lower-case MSIX package family name when known
    bool trustedIdentity = true;                   // false when exe is borrowed solely for display fallback
    HWND hostWindow = nullptr; // callback owner, which can exit before the tray host's next prune
    tray::TargetKey Target() const { return {shell, runtimeId, recordId, exe, tip}; }
    tray::TargetKey ActionTarget() const { return explorerTarget.value_or(Target()); }
};

namespace tray_detail {
struct Found {
    winrt::com_ptr<IUnknown> element;
    HWND host = nullptr;    // the XAML button's top-level window: the taskbar or the overflow popup
    HWND toolbar = nullptr; // a button of the classic tray's toolbar (Windows 10): clicked by messages to it
    std::wstring tip;
    bool promoted = false;
    int index = 0;
    RECT bounds{};
    std::wstring recordId;
    tray::Method method = tray::Method::Unknown;
    std::vector<int> runtimeId;
};
struct Record {
    std::wstring id, exe, tip;
    std::vector<BYTE> png;
    bool promoted = false, hasUid = false;
    UINT uid = 0;
    GUID guid{};
    size_t order = SIZE_MAX;
    std::wstring packageFamily;
};
struct ReadDiagnostics {
    size_t records = 0, live = 0, aliases = 0, shared = 0, unknown = 0;
};
bool WaitStep(HANDLE stopEvent, DWORD ms);
tray::ShellSession ReadShellSession();
std::vector<Found> FindButtons(IUIAutomation* uia, bool& available);
std::vector<int> MatchButtons(std::vector<Found>& buttons, std::vector<Record>& records, bool& ordered, const std::vector<PinnedApp>& apps = {},
                              ReadDiagnostics* diagnostics = nullptr);
HWND OverflowWindow();
bool ShowOverflow(IUIAutomation* uia, HANDLE stopEvent = nullptr);
bool DecodeIconSnapshotPng(const std::vector<BYTE>& bytes, IconImage& out);

inline bool AllowCoreRecordAppIconResolve(bool hasDesktopAgent, PrivilegeMode mode) { return !hasDesktopAgent && mode != PrivilegeMode::ElevatedSplit; }

template<class DecodeFn, class AppIconFn>
inline tray::Artwork ResolveRecordArtworkForPrivilege(bool allowAppIconResolve, DecodeFn&& decodePng, AppIconFn&& resolveAppIcon)
{
    return tray::LoadArtwork(std::forward<DecodeFn>(decodePng), [&] { return allowAppIconResolve && resolveAppIcon(); });
}

template<class DecodeFn, class AppIconFn, class SafeExeIconFn> inline tray::Artwork
ResolveRecordArtworkForPrivilege(bool allowAppIconResolve, DecodeFn&& decodePng, AppIconFn&& resolveAppIcon, SafeExeIconFn&& resolveSafeExeIcon)
{
    return tray::LoadArtwork(std::forward<DecodeFn>(decodePng), [&] {
        if (allowAppIconResolve)
            return resolveAppIcon() || resolveSafeExeIcon();
        return resolveSafeExeIcon();
    });
}

inline bool IconMatchesTrustedExe(const TrayIcon& icon, const std::wstring& lowerExe)
{
    return icon.trustedIdentity && !icon.exe.empty() && (FoldCase(icon.exe) == lowerExe || FinalPathFolded(icon.exe) == FinalPathFolded(lowerExe));
}

bool CanOpenExistingIcon(const TrayIcon& icon);

inline const TrayIcon* SelectOpenExistingIcon(const std::vector<TrayIcon>& current, const std::wstring& lowerExe, DWORD preferredPid, bool allowOtherPid = true)
{
    // A stored Explorer registration may have no button. Prefer a live callback
    // over that record without losing the requested account or attention order.
    const auto rank = [preferredPid](const TrayIcon& item) {
        const DWORD pid = item.pid ? item.pid : tray::RecordPid(item.recordId);
        return std::tuple{preferredPid && pid == preferredPid, item.flashing, !item.hostKey.empty(), !item.fromRecord};
    };
    const TrayIcon* chosen = nullptr;
    for (const TrayIcon& icon : current) {
        if (!IconMatchesTrustedExe(icon, lowerExe) || !CanOpenExistingIcon(icon))
            continue;
        const DWORD iconPid = icon.pid ? icon.pid : tray::RecordPid(icon.recordId);
        if (preferredPid && !allowOtherPid && iconPid != preferredPid)
            continue;
        if (!chosen || rank(icon) > rank(*chosen))
            chosen = &icon;
    }
    return chosen;
}

template<class JobT> inline void DequeueOrRecoveryRefresh(std::deque<JobT>& jobs, JobT& out, std::chrono::steady_clock::time_point& retryAt)
{
    if (jobs.empty()) {
        out = JobT{};
        out.refresh = true;
        retryAt = std::chrono::steady_clock::time_point::max();
        return;
    }
    out = std::move(jobs.front());
    jobs.pop_front();
}

enum class HostedArtworkSource { None, HostReal, Explorer, HostFallback };

inline HostedArtworkSource ChooseHostedArtwork(bool hasHostImage, bool hostImageIsFallback, bool hasExplorerImage)
{
    if (hasHostImage && !hostImageIsFallback)
        return HostedArtworkSource::HostReal;
    if (hasExplorerImage)
        return HostedArtworkSource::Explorer;
    if (hasHostImage)
        return HostedArtworkSource::HostFallback;
    return HostedArtworkSource::None;
}

inline int GlyphTone(const IconImage& img)
{
    size_t opaque = 0, light = 0, dark = 0, colorful = 0;
    const auto& data = img.Bytes();
    for (size_t i = 0; i + 3 < data.size(); i += 4) {
        const int a = data[i + 3];
        if (a < 64)
            continue;
        ++opaque;
        const int b = data[i] * 255 / a, g = data[i + 1] * 255 / a, r = data[i + 2] * 255 / a;
        const int chroma = std::max({r, g, b}) - std::min({r, g, b}), lum = (54 * r + 183 * g + 19 * b) >> 8;
        if (chroma >= 48)
            ++colorful;
        else if (chroma < 40 && lum > 200)
            ++light;
        else if (chroma < 40 && lum < 60)
            ++dark;
    }
    // Skip full-bleed tiles and padded light/dark tiles carrying a coloured mark (e.g. Atrium's
    // own white squircle + blue A) so their background is never inverted as a monochrome glyph.
    if (opaque < 8 || opaque * 4 > data.size() / 4 * 3 || colorful * 100 >= opaque * 15)
        return 0;
    return light * 10 >= opaque * 6 ? 1 : dark * 10 >= opaque * 6 ? -1 : 0;
}

inline IconImage InkedGlyph(const IconImage& img, int tone)
{
    std::vector<uint8_t> px = img.Bytes();
    const int ink[3] = {tone > 0 ? 0x17 : 255, tone > 0 ? 0x13 : 255, tone > 0 ? 0x11 : 255};
    const int strength = tone > 0 ? 235 : 245;
    for (size_t i = 0; i + 3 < px.size(); i += 4) {
        const int a = px[i + 3];
        if (!a)
            continue;
        const int b = px[i] * 255 / a, g = px[i + 1] * 255 / a, r = px[i + 2] * 255 / a;
        const int chroma = std::max({r, g, b}) - std::min({r, g, b}), lum = (54 * r + 183 * g + 19 * b) >> 8;
        if (chroma >= 48 || (tone > 0 ? lum < 128 : lum >= 128))
            continue;
        const int na = a * strength / 255;
        for (int k = 0; k < 3; ++k)
            px[i + size_t(k)] = uint8_t(ink[k] * na / 255);
        px[i + 3] = uint8_t(na);
    }
    return IconImage::FromBgra(img.width, img.height, std::move(px));
}

inline std::pair<std::shared_ptr<const IconImage>, bool> MakeInked(const IconImage& img)
{
    const int tone = img.Empty() ? 0 : GlyphTone(img);
    return {tone ? std::make_shared<const IconImage>(InkedGlyph(img, tone)) : nullptr, tone > 0};
}

inline bool HasUnmatchedLive(const std::vector<tray::Record>& rs, const tray::Result& initial, const std::wstring& path)
{
    return std::ranges::any_of(rs, [&](const tray::Record& r) {
        const size_t idx = size_t(&r - rs.data());
        return r.live && r.exe == path && std::ranges::none_of(initial.items, [&](const tray::Pair& item) { return item.record == idx; });
    });
}

inline void FillDiagnostics(const std::vector<tray::Record>& rs, const tray::Result& result, ReadDiagnostics* d)
{
    if (!d)
        return;
    *d = {rs.size()};
    for (size_t r = 0; r < rs.size(); ++r)
        d->live += rs[r].live, d->aliases += result.aliases[r] != tray::kNone && result.aliases[r] != r, d->shared += result.sharedPlace[r];
    for (const auto& item : result.items)
        d->unknown += item.method == tray::Method::Unknown;
}

inline std::vector<TrayIcon> InWindowsOrder(std::vector<TrayIcon> list)
{
    std::ranges::stable_sort(list, [](const TrayIcon& a, const TrayIcon& b) { return a.order < b.order; });
    std::map<std::wstring, int> counts;
    for (size_t i = 0; i < list.size(); ++i)
        list[i].index = int(i), list[i].exeOrdinal = list[i].exe.empty() ? -1 : counts[list[i].exe]++;
    return list;
}

inline bool SameTrayIcon(const TrayIcon& a, const TrayIcon& b)
{
    return a.tip == b.tip && a.exe == b.exe && a.image == b.image && a.imageVersion == b.imageVersion && a.inked == b.inked &&
           a.inkedOnLight == b.inkedOnLight && a.promoted == b.promoted && a.index == b.index && a.runtimeId == b.runtimeId && a.shell == b.shell &&
           a.matchMethod == b.matchMethod && a.fromRecord == b.fromRecord && a.recordId == b.recordId && a.hostKey == b.hostKey && a.pid == b.pid &&
           a.appTooltip == b.appTooltip && a.flashing == b.flashing && a.order == b.order && a.exeOrdinal == b.exeOrdinal &&
           a.explorerTarget == b.explorerTarget && a.packageFamily == b.packageFamily && a.trustedIdentity == b.trustedIdentity && a.hostWindow == b.hostWindow;
}

template<class InkCache> inline TrayIcon BuildHostedIcon(const HostIcon& h, const tray::HostedEntry& entry, const TrayIcon* displayFb, const TrayIcon* targetFb,
                                                         const std::map<std::wstring, size_t>& order, InkCache& ink, InkCache& newInk, ULONGLONG now)
{
    static const tray::ShellSession kHostShell{1, 1, 1};
    const bool hasExe = !h.exe.empty();
    const bool canSendHosted = h.callback != 0;
    const TrayIcon* identityFb = !canSendHosted ? (targetFb ? targetFb : displayFb) : nullptr;
    TrayIcon t{entry.tip, hasExe ? h.exe : (displayFb ? displayFb->exe : std::wstring{})};
    t.hostKey = canSendHosted ? h.key : std::wstring{};
    t.hostWindow = canSendHosted ? h.hwnd : nullptr;
    t.pid = h.pid;
    t.appTooltip = h.version >= 4 && !h.showTip;
    t.flashing = h.flashUntil > now;
    t.trustedIdentity = hasExe || targetFb != nullptr || identityFb != nullptr;
    t.packageFamily = hasExe     ? (!h.packageFamily.empty() ? h.packageFamily : ExtractPackageFamilyName(h.exe)) :
                      targetFb   ? targetFb->packageFamily :
                      identityFb ? identityFb->packageFamily :
                                   h.packageFamily;
    t.order = displayFb && displayFb->order != SIZE_MAX ? displayFb->order : order.contains(L"exe:" + t.exe) ? order.at(L"exe:" + t.exe) : SIZE_MAX;
    for (const auto& k : {L"uid:" + t.exe + L"|" + std::to_wstring(h.uid), h.key})
        if (auto o = order.find(k); o != order.end())
            t.order = o->second;
    if (t.tip.empty())
        t.tip = displayFb && !displayFb->tip.empty() ? displayFb->tip : entry.fallbackTip;
    if (identityFb) {
        t.recordId = identityFb->recordId;
        t.shell = identityFb->shell;
        t.runtimeId = identityFb->runtimeId;
        t.promoted = identityFb->promoted;
        t.fromRecord = identityFb->fromRecord;
        t.matchMethod = identityFb->matchMethod;
        t.explorerTarget = identityFb->Target();
    } else {
        t.recordId = L"host:" + h.key;
        t.shell = kHostShell;
        t.matchMethod = L"host";
        if (targetFb)
            t.explorerTarget = targetFb->Target();
    }
    const auto artSrc = ChooseHostedArtwork(h.image != nullptr, h.imageIsFallback, displayFb && displayFb->image);
    if (artSrc == HostedArtworkSource::Explorer) {
        t.image = displayFb->image, t.imageVersion = displayFb->imageVersion, t.inked = displayFb->inked, t.inkedOnLight = displayFb->inkedOnLight;
    } else if (artSrc != HostedArtworkSource::None) {
        t.image = h.image, t.imageVersion = h.imageVersion;
        if (auto [it, fresh] = ink.try_emplace(h.imageVersion); fresh)
            it->second = MakeInked(*t.image), newInk.try_emplace(h.imageVersion, it->second);
        t.inked = ink[h.imageVersion].first, t.inkedOnLight = ink[h.imageVersion].second;
    }
    return t;
}

} // namespace tray_detail

class TrayModel {
public:
    // Posts msg: 0=list changed, 1=observed app response, 2=verified native popup,
    // 3=needs user intervention, 4=accepted/unconfirmed (quiet), 5=explicit popup opened,
    // 6=yield tray panel topmost Z-order before physical pointer right-click fallback.
    // No HRESULT is treated as an application acknowledgement.
    TrayModel(HWND notify, UINT msg, std::function<std::vector<PinnedApp>()> appNames = {});
    ~TrayModel();
    TrayModel(const TrayModel&) = delete;
    TrayModel& operator=(const TrayModel&) = delete;

    void Refresh(); // asynchronous
    std::vector<TrayIcon> Icons() const
    {
        std::lock_guard g(mutex_);
        return snapshot_ ? *snapshot_ : std::vector<TrayIcon>{};
    }
    bool Loaded() const
    {
        std::lock_guard g(mutex_);
        return loaded_;
    }
    bool Available() const // the shell's tray was found in the last read
    {
        std::lock_guard g(mutex_);
        return available_;
    }
    // A left click (Invoke) or a right click (the context menu) on `icon`.
    void Click(const TrayIcon& icon, bool right, RECT cell = {});
    void DoubleClick(const TrayIcon& icon, bool continuation = false, RECT cell = {});
    void OpenSystemTray(); // explicit asynchronous fallback
    // GetLastInputInfo time of the last real pointer click sent to a tray button (0: none).
    static DWORD LastSyntheticInput();
    // True while the physical pointer right-click fallback is moving the cursor.
    static bool SyntheticPointerInFlight() { return tray::g_pointerInFlight; }
    // Opens an existing background session; false when the app is not in the tray/running.
    bool OpenExisting(const std::wstring& exe, DWORD preferredPid = 0, bool allowOtherPid = true);
    // Activates a known tray icon and permits program-wake fallback when no UI window shows.
    bool OpenIcon(const TrayIcon& icon);
    // The tray host (setting `trayHost`): the apps' icons as they send them, clicked with
    // the shell's own messages. Icons only Explorer's tray has stay in the list. UI thread.
    void SetDesktopAgent(DesktopAgentClient* agent)
    {
        // A detach must finish before the client can be shut down. Never hold
        // the snapshot lock across a pipe round trip.
        std::scoped_lock buildGuard(snapshotBuildMutex_, dispatchMutex_);
        std::lock_guard g(mutex_);
        desktopAgent_.store(agent);
        hostInk_.clear();
    }
    void SetSnapshotForTest(std::vector<TrayIcon> icons)
    {
        std::lock_guard g(mutex_);
        snapshot_ = std::make_shared<const std::vector<TrayIcon>>(std::move(icons));
    }
    void NotifyRemoteChanged(bool refresh = false)
    {
        RebuildSnapshot(refresh);
        if (refresh)
            Refresh();
    }
    void SetHosting(bool on);
    bool Hosting() const
    {
        if (DesktopAgentClient* agent = desktopAgent_.load())
            return agent->Hosting();
        return host_ != nullptr;
    }
    bool HostingSynced(bool on) const
    {
        if (DesktopAgentClient* agent = desktopAgent_.load())
            return agent->HostingSynced(on);
        std::lock_guard g(mutex_);
        return on == (host_ != nullptr);
    }
    bool HostYielded() const
    {
        if (DesktopAgentClient* agent = desktopAgent_.load())
            return agent->Yielded();
        std::lock_guard g(mutex_);
        return host_ && host_->Yielded();
    }
    TrayHostYieldReason HostYieldReason() const
    {
        if (DesktopAgentClient* agent = desktopAgent_.load())
            return agent->YieldReason();
        std::lock_guard g(mutex_);
        return host_ ? host_->YieldReason() : TrayHostYieldReason::None;
    }
    // A hosted icon only (the shell protocol has these; Explorer's buttons do not):
    // the middle button, and the pointer resting on an icon (null: on none).
    void MiddleClick(const TrayIcon& icon, RECT cell = {});
    HostSendStatus SendHosted(const std::wstring& key, tray::HostAction action, POINT at, RECT cell);
    void Hover(const TrayIcon* icon, RECT cell = {});
    void SetHostPlaces(RECT anchor)
    {
        if (DesktopAgentClient* agent = desktopAgent_.load())
            agent->SetPlaces(anchor);
        else if (host_)
            host_->SetPlaces(anchor);
    }
    // The programs whose tray icon flashes now (hosted icons only): a message waiting.
    std::vector<std::wstring> Flashing() const
    {
        if (DesktopAgentClient* agent = desktopAgent_.load())
            return !agent->Yielded() ? agent->Flashing() : std::vector<std::wstring>{};
        std::lock_guard g(mutex_);
        return host_ && !host_->Yielded() ? host_->Flashing() : std::vector<std::wstring>{};
    }
    std::vector<FlashingTrayIcon> FlashingIcons() const
    {
        if (DesktopAgentClient* agent = desktopAgent_.load())
            return !agent->Yielded() ? agent->FlashingIcons() : std::vector<FlashingTrayIcon>{};
        std::lock_guard g(mutex_);
        return host_ && !host_->Yielded() ? host_->FlashingIcons() : std::vector<FlashingTrayIcon>{};
    }

    // First line of a tooltip, for display.
    static std::wstring Title(const std::wstring& tip) { return tray::Title(tip); }

private:
    struct Job {
        bool refresh = false;
        TrayIcon icon;
        tray::Action action = tray::Action::Left;
        bool systemTray = false;
        bool allowProgramWake = false;
        bool resolveMeta = false;
        std::vector<std::wstring> metaExes;
        std::optional<tray::HostAction> remote;
        POINT at{};
        RECT cell{};
    };
    struct WorkerState;
    void Worker();
    bool DequeueWorkerJob(WorkerState& ws, Job& job);
    void RunClickJob(IUIAutomation* uia, const Job& job, const tray::ShellSession& session, ULONGLONG findStart);
    void RunRefreshJob(WorkerState& ws, const tray::ShellSession& session, ULONGLONG findStart);
    void RunMetaJob(const std::vector<std::wstring>& exes);
    void EnqueueMetaJobLocked(std::vector<std::wstring> exes);
    void RebuildSnapshot(bool forceNotify, std::optional<bool> shellAvailable = std::nullopt);
    bool ClickHosted(const TrayIcon& icon, tray::HostAction action, RECT cell = {}, bool allowProgramWake = false);
    void EnqueueUrgent(Job job);
    bool DispatchRemote(Job& job);
    static void PrepareFallback(Job& job, tray::HostAction action);
    HWND notify_;
    UINT msg_;
    std::function<std::vector<PinnedApp>()> appNames_;
    HANDLE stopEvent_ = nullptr;
    mutable std::mutex mutex_;
    std::mutex snapshotBuildMutex_, dispatchMutex_;
    std::condition_variable cv_;
    std::deque<Job> jobs_;
    std::vector<TrayIcon> icons_;
    std::shared_ptr<const std::vector<TrayIcon>> snapshot_;
    bool loaded_ = false, available_ = false, stop_ = false;
    std::thread thread_;
    std::atomic<DesktopAgentClient*> desktopAgent_{nullptr};
    std::unique_ptr<TrayHost> host_;
    std::vector<HostIcon> lastHosted_; // snapshotBuildMutex_: the hosted icons of the last rebuild
    // Ink for a hosted one-shade glyph, by picture version.
    mutable std::map<uint64_t, std::pair<std::shared_ptr<const IconImage>, bool>> hostInk_;
    mutable std::map<std::wstring, std::pair<std::wstring, std::wstring>> hostNames_; // FileDescription and ProductName, for icons without a tooltip
    // Windows' order of the icons by "guid:{...}", "uid:<exe>|<uid>" and "exe:<exe>" (the first of the program).
    std::map<std::wstring, size_t> windowsOrder_;
    tray::ShellSession lastReconcileSession_; // worker: what the last "reconcile" line said
    size_t lastReconcileRecords_ = 0, lastReconcileLive_ = 0;
};

// Syncs the `trayHost` setting against the active epoch's confirmed state so a failed
// start or stop is retried even if the same boolean setting is applied again.
inline bool ApplyTrayHostSetting(TrayModel* tray, bool enabled)
{
    if (!tray || tray->HostingSynced(enabled))
        return false;
    tray->SetHosting(enabled);
    Log(L"core: tray host %s", tray->Hosting() ? L"on" : enabled ? L"failed to start" : L"off");
    return true;
}

} // namespace atrium
