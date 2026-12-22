// The tray host (setting `trayHost`, "Host the tray"): Atrium receives the apps'
// notification-area icons itself, as the shell does, instead of reading them back
// from Explorer's tray.
//
// Shell_NotifyIcon sends its data to the first window of class Shell_TrayWnd
// (WM_COPYDATA). Atrium keeps a hidden window of that class ahead of Explorer's,
// takes a copy of every add, change and removal (the live picture, the tooltip,
// the callback message, the protocol version) and passes each call on to Explorer
// unchanged, so the system tray stays complete and takes over again the moment
// the window is gone. Every other message to the window goes on to Explorer's
// taskbar too. Apps that were already running add their icons again on
// TaskbarCreated, which the host broadcasts when it starts (and again after
// Explorer restarts). Clicks and hovering are the callback messages the shell
// itself sends (shell/tray_protocol.h). Nothing is injected anywhere. The pattern
// is ManagedShell's TrayService (Cairo, RetroBar).
//
// Never in the way of Windows: the window has a thread of its own (a busy UI
// thread never holds up an app's call); a failure while reading a call still
// passes it on; another program's tray host in front is left there; and the
// guard process puts Explorer's taskbar in front if the window stops answering.
#pragma once

#include "icon_image.h"
#include "shell/tray_protocol.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace atrium {

enum class TrayHostYieldReason { None, OtherProcess, RapidLoss, StartAllBack };
enum class HostSendStatus { NotSent, Partial, Sent, Unknown };

inline const wchar_t* YieldReasonName(TrayHostYieldReason reason)
{
    return reason == TrayHostYieldReason::OtherProcess ? L"other-process" :
           reason == TrayHostYieldReason::RapidLoss    ? L"rapid-loss" :
           reason == TrayHostYieldReason::StartAllBack ? L"startallback" :
                                                         L"none";
}
// Every Shell_TrayWnd in z-order with its program, logged when that changes (#146).
void LogShellTrayWindows();

inline bool ShouldYieldToStartAllBack(bool hasModule, bool disabledForCurrentUser) { return hasModule && !disabledForCurrentUser; }

struct TrayHostYieldPolicy {
    static constexpr ULONGLONG kLossWindowMs = 5000;
    static constexpr ULONGLONG kLossSampleMs = 400;
    static constexpr ULONGLONG kRapidBackoffMs = 60000;
    static constexpr int kRapidLossLimit = 6;

    DWORD shellPid = 0;
    bool hasStartAllBackModule = false;
    bool hasStartAllBack = false;
    ULONGLONG lossWindowStart = 0;
    ULONGLONG lastLossAt = 0;
    ULONGLONG retryAt = 0;
    int rapidLosses = 0;
    TrayHostYieldReason reason = TrayHostYieldReason::None;

    bool Yielded() const { return reason != TrayHostYieldReason::None; }
    TrayHostYieldReason Reason() const { return reason; }

    bool OnShellPid(DWORD pid, bool hasModule, bool disabledForCurrentUser)
    {
        if (pid == shellPid)
            return false;
        shellPid = pid;
        hasStartAllBackModule = hasModule;
        const bool active = ShouldYieldToStartAllBack(hasModule, disabledForCurrentUser);
        hasStartAllBack = active;
        ResetLoss();
        const bool wasYielded = Yielded();
        reason = active ? TrayHostYieldReason::StartAllBack : TrayHostYieldReason::None;
        return wasYielded && !active;
    }

    bool OnShellPid(DWORD pid, bool startAllBack) { return OnShellPid(pid, startAllBack, false); }

    bool OnStartAllBackActive(bool active)
    {
        if (active == hasStartAllBack)
            return false;
        hasStartAllBack = active;
        ResetLoss();
        if (active) {
            reason = TrayHostYieldReason::StartAllBack;
            return false;
        }
        const bool cleared = (reason == TrayHostYieldReason::StartAllBack);
        if (cleared)
            reason = TrayHostYieldReason::None;
        return cleared;
    }

    bool OnFirst()
    {
        if (hasStartAllBack) {
            reason = TrayHostYieldReason::StartAllBack;
            return false;
        }
        ResetLoss();
        const bool wasYielded = Yielded();
        reason = TrayHostYieldReason::None;
        return wasYielded;
    }

    bool OnOtherProcess()
    {
        lossWindowStart = 0;
        lastLossAt = 0;
        rapidLosses = 0;
        if (reason == TrayHostYieldReason::StartAllBack)
            return false;
        const bool newlyYielded = (reason == TrayHostYieldReason::None);
        reason = TrayHostYieldReason::OtherProcess;
        return newlyYielded;
    }

    bool OnExplorerFirst(ULONGLONG now, bool& newlyYielded)
    {
        newlyYielded = false;
        if (hasStartAllBack) {
            newlyYielded = (reason == TrayHostYieldReason::None);
            reason = TrayHostYieldReason::StartAllBack;
            return false;
        }
        if (reason == TrayHostYieldReason::RapidLoss) {
            if (now < retryAt)
                return false;
            reason = TrayHostYieldReason::None;
            ResetLoss();
        } else if (reason == TrayHostYieldReason::OtherProcess) {
            reason = TrayHostYieldReason::None;
            ResetLoss();
        }
        if (rapidLosses > 0 && now >= lastLossAt && now - lastLossAt < kLossSampleMs)
            return true;
        lastLossAt = now;
        if (rapidLosses == 0 || now - lossWindowStart > kLossWindowMs) {
            lossWindowStart = now;
            rapidLosses = 1;
        } else {
            ++rapidLosses;
        }
        if (rapidLosses >= kRapidLossLimit) {
            reason = TrayHostYieldReason::RapidLoss;
            retryAt = now + kRapidBackoffMs;
            newlyYielded = true;
            return false;
        }
        return true;
    }

private:
    void ResetLoss() { lossWindowStart = 0, lastLossAt = 0, retryAt = 0, rapidLosses = 0; }
};

struct FlashingTrayIcon {
    std::wstring hostKey, exe, tip;
    DWORD pid = 0;
    HWND hwnd = nullptr;
    bool operator==(const FlashingTrayIcon&) const = default;
};

struct HostIcon {
    std::wstring key;  // "guid:{...}" or "hwnd:<hwnd>:<uid>"
    HWND hwnd = nullptr;
    UINT uid = 0;
    UINT callback = 0;       // 0: the app takes no clicks
    UINT version = 0;        // NOTIFYICON_VERSION; 0 for the oldest protocol
    bool versionExplicit = false; // true once NIM_SETVERSION set `version`
    bool showTip = false;    // NIF_SHOWTIP: a version 4 app wants the standard tooltip, no popup requests
    std::wstring tip;
    std::wstring exe;           // lower-case full path of the window's process
    std::wstring packageFamily; // lower-case MSIX package family name when known
    DWORD pid = 0;
    std::shared_ptr<const IconImage> image;
    uint64_t imageVersion = 0;
    bool hidden = false; // NIS_HIDDEN
    uint64_t added = 0;  // order of arrival
    tray::IconFlashState flash; // picture changes for a flashing icon
    ULONGLONG flashUntil = 0;   // flashing (a new message in QQ or WeChat) until then
    bool imageIsFallback = false;
    std::wstring fallbackAttemptedKey;
};

namespace tray {

// ChatGPT can show its hidden maximized window over the whole monitor on a tray
// click. Only put back a known work-area placement on the same display.
struct TrayRestore {
    HWND window = nullptr;
    DWORD pid = 0;
    RECT work{};
    ULONGLONG until = 0;

    bool NeedsCorrection(const MONITORINFO& display, const RECT& current) const
    {
        const RECT& screen = display.rcMonitor;
        return EqualRect(&work, &display.rcWork) && work.top > screen.top && current.left <= screen.left && current.top <= screen.top &&
               current.right >= screen.right && current.bottom >= screen.bottom;
    }
};

inline bool ShouldQueryHostOwnerIdentity(bool exists, HWND iconHwnd, DWORD iconPid, const std::wstring& iconExe, HWND msgHwnd, DWORD livePid)
{
    return msgHwnd != nullptr && livePid != 0 && (!exists || iconHwnd != msgHwnd || iconPid != livePid || iconExe.empty());
}

inline bool ApplyHostOwnerIdentity(HWND& iconHwnd, DWORD& iconPid, std::wstring& iconExe, std::wstring& iconFamily, HWND msgHwnd, DWORD livePid, bool didQuery,
                                   DWORD queriedPid, std::wstring queriedExe, std::wstring queriedFamily)
{
    if (!msgHwnd)
        return false;
    const DWORD effectivePid = didQuery ? queriedPid : livePid;
    if (effectivePid == 0) {
        const bool invalidated = (iconHwnd == msgHwnd) && (iconPid != 0 || !iconExe.empty() || !iconFamily.empty());
        if (iconHwnd == msgHwnd)
            iconPid = 0, iconExe.clear(), iconFamily.clear();
        return invalidated;
    }
    if (iconHwnd != msgHwnd || iconPid != effectivePid) {
        const bool changedExisting = (iconHwnd != nullptr);
        iconHwnd = msgHwnd, iconPid = effectivePid;
        iconExe = didQuery ? std::move(queriedExe) : std::wstring{};
        iconFamily = didQuery ? std::move(queriedFamily) : std::wstring{};
        return changedExisting;
    }
    if (didQuery && iconExe.empty() && !queriedExe.empty())
        iconExe = std::move(queriedExe);
    if (didQuery && iconFamily.empty() && !queriedFamily.empty())
        iconFamily = std::move(queriedFamily);
    return false;
}

template<class IconT> inline void ApplyHostOwnerAndResetStaleArtwork(IconT& icon, HWND msgHwnd, DWORD livePid, bool didQuery, DWORD queriedPid,
                                                                     std::wstring queriedExe, std::wstring queriedFamily)
{
    if (ApplyHostOwnerIdentity(icon.hwnd, icon.pid, icon.exe, icon.packageFamily, msgHwnd, livePid, didQuery, queriedPid, std::move(queriedExe),
                               std::move(queriedFamily))) {
        icon.version = 0;
        icon.versionExplicit = false;
        icon.showTip = false;
        icon.image.reset();
        icon.imageVersion = 0;
        icon.imageIsFallback = false;
        icon.fallbackAttemptedKey.clear();
        icon.flash = {};
        icon.flashUntil = 0;
    }
}

struct FallbackArtworkJob {
    std::wstring cacheKey, exe, packageFamily;
};

template<class IconMap, class CacheMap, class InFlightSet>
inline std::optional<FallbackArtworkJob> PickNextFallbackArtworkJob(const IconMap& icons, const CacheMap& cache, InFlightSet& inFlight, size_t maxInFlight)
{
    if (inFlight.size() >= maxInFlight)
        return std::nullopt;
    for (const auto& [k, ic] : icons) {
        (void)k;
        if (ic.image || ic.exe.empty() || ic.pid == 0)
            continue;
        const std::wstring cacheKey = ic.exe + L"\n" + ic.packageFamily;
        if (ic.fallbackAttemptedKey == cacheKey || cache.contains(cacheKey))
            continue;
        if (inFlight.insert(cacheKey).second)
            return FallbackArtworkJob{cacheKey, ic.exe, ic.packageFamily};
    }
    return std::nullopt;
}

template<class IconMap, class CacheMap, class OrderDeque, class InFlightSet, class ImagePtr>
inline bool CompleteFallbackArtworkJob(IconMap& icons, CacheMap& cache, OrderDeque& order, InFlightSet& inFlight, size_t maxCache,
                                       const FallbackArtworkJob& job, const ImagePtr& resolved, uint64_t& nextImage, uint64_t imageBase)
{
    inFlight.erase(job.cacheKey);
    if (auto [it, fresh] = cache.emplace(job.cacheKey, resolved); !fresh)
        it->second = resolved;
    else if (order.push_back(job.cacheKey), order.size() > maxCache)
        cache.erase(order.front()), order.pop_front();
    bool updated = false;
    for (auto& [k, ic] : icons) {
        (void)k;
        if (ic.exe != job.exe || ic.packageFamily != job.packageFamily)
            continue;
        ic.fallbackAttemptedKey = job.cacheKey;
        if (resolved && !ic.image)
            ic.image = resolved, ic.imageVersion = imageBase + ++nextImage, ic.imageIsFallback = true, updated = true;
    }
    return updated;
}

template<class IconT, class CacheMap, class InFlightSet> inline std::optional<FallbackArtworkJob>
ApplyFallbackCacheOrEnqueue(IconT& icon, const CacheMap& cache, InFlightSet& inFlight, size_t maxInFlight, uint64_t& nextImage, uint64_t imageBase)
{
    if (icon.image || icon.exe.empty() || icon.pid == 0)
        return std::nullopt;
    const std::wstring cacheKey = icon.exe + L"\n" + icon.packageFamily;
    if (icon.fallbackAttemptedKey == cacheKey)
        return std::nullopt;
    if (auto fb = cache.find(cacheKey); fb != cache.end()) {
        icon.fallbackAttemptedKey = cacheKey;
        if (fb->second)
            icon.image = fb->second, icon.imageVersion = imageBase + ++nextImage, icon.imageIsFallback = true;
        return std::nullopt;
    }
    if (inFlight.size() < maxInFlight && inFlight.insert(cacheKey).second)
        return FallbackArtworkJob{cacheKey, icon.exe, icon.packageFamily};
    return std::nullopt;
}

inline const wchar_t* TrayMsgName(DWORD message)
{
    return message == NIM_ADD        ? L"add" :
           message == NIM_MODIFY     ? L"modify" :
           message == NIM_DELETE     ? L"delete" :
           message == NIM_SETFOCUS   ? L"focus" :
           message == NIM_SETVERSION ? L"version" :
                                       L"?";
}

inline const wchar_t* TrayActionName(tray::HostAction action)
{
    return action == tray::HostAction::Left               ? L"click" :
           action == tray::HostAction::Right              ? L"right click" :
           action == tray::HostAction::Middle             ? L"middle click" :
           action == tray::HostAction::Double             ? L"double click" :
           action == tray::HostAction::DoubleContinuation ? L"second click" :
           action == tray::HostAction::Open               ? L"open" :
                                                            L"hover";
}

template<class IconMap> inline std::vector<HostIcon> SortedHostIcons(const IconMap& icons)
{
    std::vector<HostIcon> out;
    out.reserve(icons.size());
    for (const auto& [key, icon] : icons)
        out.push_back(icon);
    std::ranges::sort(out, [](const HostIcon& a, const HostIcon& b) { return a.added < b.added; });
    return out;
}

template<class IconMap> inline std::vector<std::wstring> CollectFlashingExes(const IconMap& icons, ULONGLONG now)
{
    std::vector<std::wstring> out;
    for (const auto& [key, icon] : icons)
        if (icon.flash.until > now && !icon.exe.empty())
            out.push_back(icon.exe);
    return out;
}

template<class IconMap> inline std::vector<FlashingTrayIcon> CollectFlashingIcons(const IconMap& icons, ULONGLONG now)
{
    std::vector<FlashingTrayIcon> out;
    for (const auto& [key, icon] : icons)
        if (icon.flash.until > now && (!icon.exe.empty() || icon.pid != 0))
            out.push_back({key, icon.exe, icon.tip, icon.pid, icon.hwnd});
    return out;
}

// Explorer's Shell_TrayWnd properties read by SHCore!GetDpiForShellUIComponent;
// missing on the first Shell_TrayWnd makes it fall back to 96 DPI.
inline constexpr const wchar_t* kTaskbarDpiProps[] = {
    L"TaskbarDPI_AllTaskbars",
    L"TaskbarDPI_NotificationArea",
    L"TaskbarDPI_Deskband",
};

inline void MirrorTaskbarDpiProps(HWND target, HWND source)
{
    if (!target)
        return;
    for (const wchar_t* prop : kTaskbarDpiProps) {
        const HANDLE want = source ? GetPropW(source, prop) : nullptr;
        if (want == GetPropW(target, prop))
            continue;
        if (want)
            SetPropW(target, prop, want);
        else
            RemovePropW(target, prop);
    }
}

inline void RemoveTaskbarDpiProps(HWND target)
{
    if (!target)
        return;
    for (const wchar_t* prop : kTaskbarDpiProps)
        RemovePropW(target, prop);
}

} // namespace tray

class TrayHost {
public:
    // Posts `msg` (wParam 0) to `notify` when the icons change (unless `onIconsChange` handles it). `readyWaitMs` and `startDelayMs` are for tests only.
    TrayHost(HWND notify, UINT msg, DWORD readyWaitMs = 3000, DWORD startDelayMs = 0, std::function<void()> onYieldChange = {},
             std::function<void()> onIconsChange = {});
    ~TrayHost();
    TrayHost(const TrayHost&) = delete;
    TrayHost& operator=(const TrayHost&) = delete;

    bool Running() const { return window_.load() != nullptr; }
    // Another program's tray host (RetroBar, a second shell) is in front: Atrium
    // leaves it there and reads Explorer's tray meanwhile.
    bool Yielded() const { return yielded_; }
    TrayHostYieldReason YieldReason() const { return yieldReason_.load(); }
    std::vector<HostIcon> Icons() const;
    // The programs whose icon flashes now: QQ and WeChat flash theirs for a new message (they
    // have no window to flash while they sit in the tray).
    std::vector<std::wstring> Flashing() const;
    std::vector<FlashingTrayIcon> FlashingIcons() const;
    // Sends the shell's notifications for `action` on `key` at the screen point `at`
    // (the panel's pointer). Returns NotSent when nothing could be delivered, Partial
    // when delivery failed mid-sequence, or Sent when all notifications were queued.
    HostSendStatus Send(const std::wstring& key, tray::HostAction action, POINT at, RECT cell = {});
    // The pointer rests on `key` (empty: on none): the arrival, and for a version 4
    // app drawing its own tooltip, its popup request after a moment and its close.
    void Hover(const std::wstring& key, POINT at, RECT cell = {});
    // Where icons are, for apps that ask (Shell_NotifyIconGetRect): around the last
    // click for the icon clicked, `anchor` (the bar's tray entry) for the others.
    void SetPlaces(RECT anchor)
    {
        std::lock_guard g(mutex_);
        anchor_ = anchor;
    }

private:
    void Run();
    static LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM w, LPARAM l);
    static void CALLBACK ShellEvent(HWINEVENTHOOK, DWORD, HWND hwnd, LONG object, LONG, DWORD, DWORD);
    LRESULT Message(HWND h, UINT m, WPARAM w, LPARAM l);
    void OnTimer(HWND h, WPARAM w);
    void HandleExplorerFront(HWND w, ULONGLONG now, bool wasYielded);
    LRESULT OnNotifyIcon(WPARAM w, const COPYDATASTRUCT* cds);
    void Record(DWORD message, DWORD cbData, const void* nidPtr, HWND hwnd, bool hasGuid, const std::wstring& key, std::shared_ptr<const IconImage> image,
                LRESULT result);
    LRESULT OnIconRect(WPARAM w, const COPYDATASTRUCT* cds);
    LRESULT Forward(UINT m, WPARAM w, LPARAM l, BOOL* sent = nullptr, DWORD* err = nullptr);
    template<class Map> static auto FindIcon(Map& icons, const std::wstring& key, bool hasGuid, HWND hwnd, UINT uid)
    {
        auto it = icons.find(key);
        if (it != icons.end() || hasGuid || !hwnd)
            return it;
        auto match = icons.end();
        for (auto cur = icons.begin(); cur != icons.end(); ++cur) {
            if (cur->second.hwnd == hwnd && cur->second.uid == uid) {
                if (match != icons.end())
                    return icons.end();
                match = cur;
            }
        }
        return match;
    }
    auto FindIconLocked(const std::wstring& key, bool hasGuid, HWND hwnd, UINT uid) { return FindIcon(icons_, key, hasGuid, hwnd, uid); }
    auto FindIconLocked(const std::wstring& key, bool hasGuid, HWND hwnd, UINT uid) const { return FindIcon(icons_, key, hasGuid, hwnd, uid); }
    bool HasIcon(const std::wstring& key, bool hasGuid, HWND hwnd, UINT uid) const
    {
        std::lock_guard g(mutex_);
        return FindIconLocked(key, hasGuid, hwnd, uid) != icons_.end();
    }
    void FinishKeepFirst(HWND first, HWND shell, DWORD shellPid, bool wasYielded);
    void ArmKeepTimer(HWND w, bool arm);
    void Broadcast();
    void KeepFirst();
    void Prune();
    void LogList();
    void Popup(bool open);
    using ArtworkJob = tray::FallbackArtworkJob;
    static constexpr size_t kMaxFallbackCache = 128;
    static constexpr size_t kMaxArtworkQueue = 64;
    void QueueArtwork(ArtworkJob job);
    void ArtworkWorker();
    void NotifyIcons() const
    {
        if (onIconsChange_)
            onIconsChange_();
        else if (notify_)
            PostMessageW(notify_, msg_, 0, 0);
    }

    HWND notify_;
    UINT msg_;
    DWORD startDelayMs_ = 0;
    std::function<void()> onYieldChange_;
    std::function<void()> onIconsChange_;
    UINT taskbarCreated_ = 0, quit_ = 0, hover_ = 0, checkRestore_ = 0;
    HANDLE ready_ = nullptr, stop_ = nullptr;
    std::atomic<HWND> window_{nullptr};
    std::atomic_bool dirty_ = false;   // changed since the last notice (posted at most every 100 ms)
    std::atomic_bool yielded_ = false;
    std::atomic<TrayHostYieldReason> yieldReason_{TrayHostYieldReason::None};
    std::atomic_bool stopping_ = false; // going: no longer moves itself in front
    std::thread thread_;
    mutable std::mutex mutex_;
    tray::TrayRestore restore_;
    std::map<std::wstring, HostIcon> icons_;
    uint64_t nextAdded_ = 0, nextImage_ = 0;
    RECT anchor_{}, clicked_{}, hovered_{};
    std::wstring clickedKey_;
    std::wstring hoverKey_, popupKey_; // host thread: the icon under the pointer, the one asked to show its popup
    POINT hoverAt_{};
    ULONGLONG lostAt_ = 0, broadcastAt_ = 0;
    TrayHostYieldPolicy yieldPolicy_;
    std::wstring loggedKeys_; // host thread: the list as last logged
    std::vector<std::wstring> flashingKeys_; // host thread: icons flashing at the last look
    bool loggedState_ = false;
    bool keepTimerArmed_ = false;
    TrayHostYieldReason lastLoggedReason_ = TrayHostYieldReason::None;
    bool loggedRefusedForward_ = false;
    std::map<std::wstring, std::shared_ptr<const IconImage>> fallbackCache_;
    std::deque<std::wstring> fallbackOrder_;
    std::unordered_set<std::wstring> fallbackInFlight_;
    std::mutex artworkMutex_;
    std::condition_variable artworkCv_;
    std::deque<ArtworkJob> artworkQueue_;
    bool artworkStop_ = false;
    std::thread artworkThread_;
};

} // namespace atrium
