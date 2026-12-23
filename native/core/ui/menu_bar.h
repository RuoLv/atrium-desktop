// The menu bar at the top of the main display, after macOS's: Atrium at the left, where macOS has its
// Apple menu (a click opens Atrium's settings), and on the right the entries chosen in menuBarItems
// (the tray, input method, weather, Bluetooth, battery, network, the control centre, now playing, the
// clock: the bar's own entries in the bar's order, opening the same panels below it), with the
// apps kept on it (menuBarApps) to their left. A kept app shows its live tray icon(s), as the tray panel
// does (the live picture, the red dot while it waits for attention, its clicks and its menu); while it has
// no tray icon its slot shows the app's own icon and a click starts it, unless menuBarAppsRunningOnly is
// on, in which case the slot is absent and its pin and place are kept for the next run. An app bar:
// it keeps its strip of the screen, so maximized windows end below it; a full-screen app in front
// has the screen and the bar goes meanwhile. Three looks (menuBarStyle): light and dark (the
// system's acrylic blur of what is behind, tinted), transparent (no backdrop; the ink follows what is
// behind it region by region, as the bar's popups do: an invisible piece of the bar's glass measures it).
// App icons can use the same ink as the controls or keep their original colours. When it steps
// aside follows menuBarAutoHide, as the taskbar's autoHide: never (its strip stays, maximized
// windows end below it, a full-screen app takes the screen unless menuBarFullscreenHide is off),
// fullscreen (a maximized, tiled or full-screen window takes the screen) or always (only the
// top edge brings it back). menuBarDodge also hides it under an overlapping window.
#pragma once

#include "icon_image.h"
#include "motion.h"
#include "pinned_app.h"
#include "render/music_bars.h"
#include "shell/displays.h"
#include "shell/network_monitor.h"
#include "shell/quota_monitor.h"
#include "shell/weather.h"
#include "status.h"
#include "design_tokens.h"
#include "ui/kit.h"
#include "ui/menu_bar_appbar.h"
#include "ui/surface.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace atrium {

class IconPack;
class GpuEngines;
struct TrayIcon;

struct MenuBarNetSpeed {
    double upBps = 0;
    double downBps = 0;
    bool linked = false;
    bool operator==(const MenuBarNetSpeed&) const = default;
};

struct MenuBarSysMon {
    int cpu = 0;
    int gpu = 0; // -1 when GPU counters are unavailable
    int ram = 0;
    bool operator==(const MenuBarSysMon&) const = default;
};

// System: light or dark as Windows' own taskbar is (SystemUsesLightTheme), following it as it changes.
enum class MenuBarStyle { Light, Dark, Transparent, System };

constexpr MenuBarStyle ParseMenuBarStyle(std::wstring_view name)
{
    return name == L"dark"        ? MenuBarStyle::Dark :
           name == L"transparent" ? MenuBarStyle::Transparent :
           name == L"system"      ? MenuBarStyle::System :
                                    MenuBarStyle::Light;
}

// Windows' "Show animations in Windows" setting.
bool MenuBarAnimationsEnabled();

// #370-4: MenuBar IME item visibility is governed by menuBar && "ime" in menuBarItems,
// independent of the Dock's imeStatus switch.
inline bool MenuBarShowsIme(bool menuBarOn, const std::vector<std::wstring>& items) { return menuBarOn && std::ranges::find(items, L"ime") != items.end(); }

inline bool ShouldEnableImeWatcher(bool barOn, bool imeStatus, bool menuBarOn, const std::vector<std::wstring>& menuBarItems)
{
    return (barOn && imeStatus) || MenuBarShowsIme(menuBarOn, menuBarItems);
}

// A saved app's resolved executable and package family, either of which can identify its live tray icon.
inline bool SameMenuBarAppIdentity(const std::pair<std::wstring, std::wstring>& a, const std::pair<std::wstring, std::wstring>& b)
{
    return (!a.first.empty() && a.first == b.first) || (!a.second.empty() && a.second == b.second);
}

enum class MenuBarAppInsertResult { Added, Existing, Full, Unmapped };

using MenuBarAppId = std::pair<std::wstring, std::wstring>;
using MenuBarAppAnchor = std::optional<MenuBarAppId>;

namespace menu_bar_detail {

template<class IdentityOf>
std::optional<size_t> AnchorIndex(const std::vector<PinnedApp>& apps, const MenuBarAppAnchor& previous, const MenuBarAppAnchor& next, IdentityOf&& identityOf)
{
    const auto find = [&](const MenuBarAppId& id) {
        return std::ranges::find_if(apps, [&](const PinnedApp& app) { return SameMenuBarAppIdentity(identityOf(app), id); });
    };
    if (next)
        if (const auto at = find(*next); at != apps.end())
            return size_t(at - apps.begin());
    if (previous)
        if (const auto at = find(*previous); at != apps.end())
            return size_t(at - apps.begin()) + 1;
    return std::nullopt;
}

template<class IdentityOf> bool MoveBetween(std::vector<PinnedApp>& apps, const MenuBarAppId& source, const MenuBarAppAnchor& previous,
                                            const MenuBarAppAnchor& next, IdentityOf&& identityOf)
{
    const auto sourceIt = std::ranges::find_if(apps, [&](const PinnedApp& app) { return SameMenuBarAppIdentity(identityOf(app), source); });
    if (sourceIt == apps.end())
        return false;
    std::vector<PinnedApp> changed = apps;
    const size_t from = size_t(sourceIt - apps.begin());
    PinnedApp moving = std::move(changed[from]);
    changed.erase(changed.begin() + ptrdiff_t(from));
    const auto insert = changed.empty() ? std::optional<size_t>(0) : AnchorIndex(changed, previous, next, identityOf);
    if (!insert)
        return false;
    changed.insert(changed.begin() + ptrdiff_t(*insert), std::move(moving));
    apps = std::move(changed);
    return true;
}

template<class IdentityOf> MenuBarAppInsertResult InsertBetween(std::vector<PinnedApp>& apps, const PinnedApp& pin, const MenuBarAppAnchor& previous,
                                                                const MenuBarAppAnchor& next, const MenuBarAppId& identity, IdentityOf&& identityOf)
{
    if (std::ranges::any_of(apps, [&](const PinnedApp& app) { return SameMenuBarAppIdentity(identityOf(app), identity); }))
        return MenuBarAppInsertResult::Existing;
    if (apps.size() >= 16)
        return MenuBarAppInsertResult::Full;
    const auto insert = apps.empty() ? std::optional<size_t>(0) : AnchorIndex(apps, previous, next, identityOf);
    if (!insert)
        return MenuBarAppInsertResult::Unmapped;
    apps.insert(apps.begin() + ptrdiff_t(*insert), pin);
    return MenuBarAppInsertResult::Added;
}

} // namespace menu_bar_detail

// SettingsServer::Modify calls this for saved first and current second. The persistent result is never overwritten by the preview result.
class MenuBarInsertChange {
public:
    MenuBarInsertChange(PinnedApp pin, MenuBarAppAnchor previous, MenuBarAppAnchor next, MenuBarAppId identity)
        : pin_(std::move(pin)),
          previous_(std::move(previous)),
          next_(std::move(next)),
          identity_(std::move(identity))
    {
    }
    template<class IdentityOf> void Apply(std::vector<PinnedApp>& apps, IdentityOf&& identityOf)
    {
        if (!started_) {
            started_ = true;
            persisted_ = menu_bar_detail::InsertBetween(apps, pin_, previous_, next_, identity_, identityOf);
        } else if (persisted_ == MenuBarAppInsertResult::Added) {
            (void)menu_bar_detail::InsertBetween(apps, pin_, previous_, next_, identity_, identityOf);
        }
    }
    MenuBarAppInsertResult PersistedResult() const { return persisted_; }

private:
    PinnedApp pin_;
    MenuBarAppAnchor previous_, next_;
    MenuBarAppId identity_;
    bool started_ = false;
    MenuBarAppInsertResult persisted_ = MenuBarAppInsertResult::Existing;
};

class MenuBarReorderChange {
public:
    MenuBarReorderChange(MenuBarAppId source, MenuBarAppAnchor previous, MenuBarAppAnchor next)
        : source_(std::move(source)),
          previous_(std::move(previous)),
          next_(std::move(next))
    {
    }
    template<class IdentityOf> void Apply(std::vector<PinnedApp>& apps, IdentityOf&& identityOf)
    {
        if (!started_) {
            started_ = true;
            moved_ = menu_bar_detail::MoveBetween(apps, source_, previous_, next_, identityOf);
        } else if (moved_) {
            (void)menu_bar_detail::MoveBetween(apps, source_, previous_, next_, identityOf);
        }
    }
    bool Moved() const { return moved_; }

private:
    MenuBarAppId source_;
    MenuBarAppAnchor previous_, next_;
    bool started_ = false, moved_ = false;
};

inline MenuBarAppId MenuBarIdentityWithPackageFamily(MenuBarAppId identity, const std::wstring& trayPackageFamily)
{
    if (identity.second.empty())
        identity.second = trayPackageFamily;
    return identity;
}

// Pure display selection for the menu bar (follows dockDisplayMode; primary first when multiple).
inline std::vector<std::wstring> ResolveMenuBarDisplays(bool menuBarOn, const std::vector<DisplayInfo>& displays, std::wstring_view dockDisplayMode,
                                                        const std::wstring& dockDisplay)
{
    std::vector<std::wstring> out;
    if (!menuBarOn || displays.empty())
        return out;
    auto primaryIt = std::ranges::find_if(displays, [](const DisplayInfo& d) { return d.primary; });
    if (primaryIt == displays.end())
        primaryIt = displays.begin();
    if (dockDisplayMode == L"primary") {
        out.push_back(primaryIt->id);
        return out;
    }
    if (dockDisplayMode == L"fixed") {
        auto it = std::ranges::find_if(displays, [&](const DisplayInfo& d) { return !dockDisplay.empty() && d.id == dockDisplay; });
        if (it == displays.end())
            it = primaryIt;
        out.push_back(it->id);
        return out;
    }
    out.reserve(displays.size());
    out.push_back(primaryIt->id);
    for (auto it = displays.begin(); it != displays.end(); ++it)
        if (it != primaryIt)
            out.push_back(it->id);
    return out;
}

// Trim transparent padding and isolate the mark from a solid icon tile. Source pixels stay untouched.
IconImage MenuBarMask(const IconImage& image);

// When the menu bar steps aside (menuBarAutoHide, menuBarFullscreenHide, menuBarDodge).
struct MenuBarVisibility {
    std::wstring autoHide = L"never"; // never | fullscreen | always
    bool fullscreenHide = true;            // never mode: a full-screen app in front steps it aside
    bool dodge = false;                    // also when an ordinary window overlaps the bar
    bool operator==(const MenuBarVisibility&) const = default;
};

// True when another display occupies any part of the strip directly above `seated`, so rigid
// above-edge sliding would bleed onto that upper monitor.
inline bool HasDisplayAbove(const std::vector<DisplayInfo>& displays, HMONITOR current, RECT seated)
{
    const LONG height = seated.bottom - seated.top;
    if (height <= 0)
        return false;
    return std::ranges::any_of(displays, [&](const DisplayInfo& d) {
        return d.monitor != current && d.bounds.left < seated.right && d.bounds.right > seated.left && d.bounds.bottom > seated.top - height &&
               d.bounds.top < seated.top;
    });
}

struct MenuBarSlideFrame {
    RECT windowRect{};
    int contentOffsetPx = 0;
    float contentAlpha = 1.f;
    bool reserveFullBuffer = false;
};

// Slide-in / retract state for the menu bar (DESIGN.md §8: Ease Out 240 ms in, faster 160 ms out,
// interruptible from the current progress).
struct MenuBarSlideState {
    static constexpr double kSlideInMs = 240.0;
    static constexpr double kSlideOutMs = 160.0;

    float value = 0.f;      // 0 = hidden above top edge, 1 = fully shown
    float startValue = 0.f; // progress when the current transition began
    double startMs = 0.0;
    bool retracting = false;

    void BeginShow(double nowMs, bool animate)
    {
        retracting = false;
        if (!animate) {
            value = startValue = 1.f;
            startMs = 0.0;
            return;
        }
        startValue = value;
        startMs = nowMs;
    }

    void BeginHide(double nowMs)
    {
        retracting = true;
        startValue = value;
        startMs = nowMs;
    }

    void ResetHidden()
    {
        value = startValue = 0.f;
        startMs = 0.0;
        retracting = false;
    }

    // Advances to `nowMs`. Returns true while animating; sets `finishedHide` once retract reaches 0.
    bool Step(double nowMs, bool& finishedHide)
    {
        finishedHide = false;
        if (retracting) {
            const float u = float(std::clamp((nowMs - startMs) / kSlideOutMs, 0.0, 1.0));
            value = startValue * (1.f - motion::EaseOut(u));
            if (u >= 1.f || value <= 0.005f) {
                value = 0.f;
                finishedHide = true;
                return false;
            }
            return true;
        }
        if (value < 0.999f) {
            const float u = float(std::clamp((nowMs - startMs) / kSlideInMs, 0.0, 1.0));
            value = startValue + (1.f - startValue) * motion::EaseOut(u);
            if (u >= 1.f || value >= 0.999f) {
                value = 1.f;
                return false;
            }
            return true;
        }
        value = 1.f;
        return false;
    }

    // Computes the HWND rectangle and D2D content offset/opacity for the current slide progress.
    // Acrylic slides the HWND itself so backdrop and content move as one solid strip (SetWindowRgn
    // does not clip DWM Acrylic); when another monitor sits directly above, the HWND stays pinned
    // to `seated.top` and shrinks height while keeping a full-size swap chain. Transparent keeps
    // the HWND stationary (for backdrop ink sampling) and translates + fades in D2D.
    MenuBarSlideFrame Frame(RECT seated, bool transparent, bool hasMonitorAbove) const
    {
        const int fullH = std::max(1, int(seated.bottom - seated.top));
        const int offsetPx = int(std::lround(-float(fullH) * (1.f - value)));
        if (offsetPx >= 0 && value >= 0.999f)
            return {seated, 0, 1.f, false};
        if (transparent)
            return {seated, offsetPx, value, false};
        if (!hasMonitorAbove)
            return {RECT{seated.left, seated.top + offsetPx, seated.right, seated.bottom + offsetPx}, 0, 1.f, false};
        const int visiblePx = std::max(1, fullH + offsetPx);
        return {RECT{seated.left, seated.top, seated.right, seated.top + visiblePx}, offsetPx, 1.f, true};
    }
};

inline size_t MenuBarInsertSlot(const std::vector<float>& centers, float x)
{
    size_t slot = 0;
    while (slot < centers.size() && x >= centers[slot])
        ++slot;
    return slot;
}

// visualApps is the left-to-right app order after lifting the dragged slot. The result is an insertion index for a new pin,
// or the moving pin's final index after removing it from the old order.
inline size_t MenuBarAppDropIndex(const std::vector<size_t>& visualApps, size_t hole, size_t appCount, std::optional<size_t> movingApp = std::nullopt)
{
    hole = std::min(hole, visualApps.size());
    if (!movingApp)
        return hole < visualApps.size() ? visualApps[hole] : appCount;
    if (*movingApp >= appCount || appCount == 0)
        return 0;
    std::vector<size_t> remaining;
    remaining.reserve(appCount - 1);
    for (size_t i = 0; i < appCount; ++i)
        if (i != *movingApp)
            remaining.push_back(i);
    auto position = [&](size_t app) { return size_t(std::ranges::find(remaining, app) - remaining.begin()); };
    for (size_t i = hole; i < visualApps.size(); ++i)
        if (visualApps[i] != *movingApp)
            return position(visualApps[i]);
    for (size_t i = hole; i-- > 0;)
        if (visualApps[i] != *movingApp)
            return position(visualApps[i]) + 1;
    return *movingApp;
}

inline bool MoveMenuBarApp(std::vector<PinnedApp>& apps, size_t from, size_t to)
{
    if (from >= apps.size() || to >= apps.size())
        return false;
    if (from == to)
        return true;
    PinnedApp moved = std::move(apps[from]);
    apps.erase(apps.begin() + ptrdiff_t(from));
    apps.insert(apps.begin() + ptrdiff_t(to), std::move(moved));
    return true;
}

struct MenuBarDropTarget {
    size_t appIndex = 0; // new pin insertion index, or the dragged pin's final index
    POINT center{};      // the insertion hole's icon centre, in screen pixels
};

// A non-activating, click-through icon layer shared by tray-to-bar and in-bar drags.
class MenuBarDragOverlay {
public:
    explicit MenuBarDragOverlay(HINSTANCE instance);
    void Show(const TrayIcon& icon, POINT center);
    void Move(POINT center);
    void Drop(POINT center);
    void Cancel();
    bool Visible() const { return surface_.Visible(); }
    bool Following() const { return surface_.Visible() && !dropping_; }
    POINT Center() const { return center_; }

private:
    static constexpr UINT_PTR kDropTimer = 0x4D44;
    static constexpr double kDropMs = 180;
    void Place(POINT center);

    Surface surface_;
    std::shared_ptr<const IconImage> image_, inked_;
    bool inkedOnLight_ = false;
    POINT center_{}, dropFrom_{}, dropTo_{};
    double dropStarted_ = 0;
    bool dropping_ = false;
};

MenuBarDragOverlay& SharedMenuBarDragOverlay();

class MenuBar {
public:
    explicit MenuBar(HINSTANCE instance, std::wstring display = {}, bool ownsSources = true);
    ~MenuBar();
    MenuBar(const MenuBar&) = delete;
    MenuBar& operator=(const MenuBar&) = delete;

    // On or off, its look, its entries (kMenuBarItems ids), the apps kept on it, and when it
    // steps aside (MenuBarVisibility); appsRunningOnly keeps a kept app's slot only while it has
    // a live tray icon. UI thread.
    void Apply(bool on, MenuBarStyle style, const std::vector<std::wstring>& items, const std::vector<PinnedApp>& apps, bool monochrome,
               const MenuBarVisibility& visibility = {}, bool appsRunningOnly = false);
    // Pictures of the active icon pack replace the kept apps' own icons (docs/ICON-PACKS.md);
    // nullptr returns to the Windows icons. Live tray icons keep theirs. UI thread.
    void SetIconPack(std::shared_ptr<IconPack> pack);
    bool On() const { return on_; }
    const std::wstring& DisplayOverride() const { return displayOverride_; }
    bool SetDisplayOverride(std::wstring display);
    HMONITOR Monitor() const { return monitor_; }
    bool OwnsSources() const { return ownsSources_; }
    // Displays, scaling or the work area changed: placed again.
    void RefreshDisplays();
    void ReleaseAppBar();
    void OnTaskbarCreated();
    void SetStatus(const SystemStatus& status);
    void SetIme(const std::wstring& glyph);
    void SetWeatherLocation(const WeatherLocationOverride& location);
    void SetWeather(const Weather& weather);
    void SetRadio(bool btPresent, bool btOn);
    void SetNetSpeed(const MenuBarNetSpeed& speed);
    void SetSysMon(const MenuBarSysMon& usage);
    void SetQuota(const QuotaReading& quota);
    // The endpoint the quota entry polls (settings: quotaUrl, quotaToken, quotaUser); UI thread.
    void SetQuotaConfig(const std::wstring& url, const std::wstring& token, const std::wstring& user);
    bool BtPresent() const { return btPresent_; }
    bool BtOn() const { return btOn_; }
    const MenuBarNetSpeed& CurrentNetSpeed() const { return netSpeed_; }
    std::shared_ptr<const GpuEngines> Engines() const { return engines_; }
    bool SamplesNetwork() const { return on_ && net_.Active(); }
    NetworkSnapshot CurrentNetwork() const { return net_.Snapshot(); }
    const MenuBarSysMon& CurrentSysMon() const { return sysMon_; }
    const QuotaReading& CurrentQuota() const { return quota_; }
    // Now playing (ExtrasHost): whether a player's session shows the entry, its level, and the track.
    void SetMusic(std::shared_ptr<MusicFeed> feed, bool shown, std::wstring tip);
    void WakeMusic(); // the music started again: its bars move
    void ReloadLanguage();
    // The bar's glass on screen (popups open below it), and an entry's ("#control", "#clock").
    RECT BarRect() const { return rect_; }
    RECT EntryRect(const std::wstring& key) const;
    // A tray icon dragged over this bar. Take freezes the target until the settings change is applied.
    const std::vector<PinnedApp>& Apps() const { return apps_; }
    std::optional<MenuBarDropTarget> TrackAppDrop(POINT screen);
    std::optional<MenuBarDropTarget> TakeAppDrop(POINT screen);
    void CancelAppDrop();

    // The control centre, or its Wi-Fi, Bluetooth, weather or network page alone.
    std::function<void(RECT anchor, RECT bar)> onControl, onWifi, onBluetooth, onWeather, onNetSpeed, onBattery, onClock, onTray, onNowPlaying, onQuota;
    std::function<void(RECT anchor, RECT bar, int metric)> onSysMon; // 0 CPU, 1 GPU, 2 RAM: the one pressed
    std::function<void()> onIme, onAtrium, onSettings, onFiles, onSpotlight;
    // The weather the entry shows, and when it changes (the weather page follows it).
    const Weather& CurrentWeather() const { return weather_; }
    std::function<void(const Weather& weather)> onWeatherChanged;
    std::function<void(bool btPresent, bool btOn)> onRadioChanged;
    std::function<void(const MenuBarNetSpeed& speed)> onNetSpeedChanged;
    std::function<void(NetworkMonitor&)> sampleNetwork;
    std::function<void()> onNetSampled;
    std::function<void(const MenuBarSysMon& usage)> onSysMonChanged, onSysMonSampled; // a new value; each second's
    std::function<void(const QuotaReading& quota)> onQuotaChanged;
    std::function<void(const PinnedApp& app)> onApp; // a kept app: to its window, or started
    std::function<bool(size_t from, size_t to)> onAppReorder; // final pin index; saves and synchronously applies the new order
    // A kept app's program (lower case; empty for a packaged app) and package family (lower case).
    std::function<std::pair<std::wstring, std::wstring>(const PinnedApp& app)> appIdentity;
    // Its tray icon(s) now (TrayModel), empty when it has none; whether that waits for attention; click & hover.
    std::function<std::shared_ptr<const TrayIcon>(const std::wstring& exe, const std::wstring& family)> trayIconFor;
    std::function<std::vector<std::shared_ptr<const TrayIcon>>(const std::wstring& exe, const std::wstring& family)> trayIconsFor;
    std::function<bool(const TrayIcon& icon)> trayAttention;
    std::function<void(const TrayIcon& icon, RECT cell, bool right)> onTrayClick;
    std::function<void(const TrayIcon* icon, RECT cell)> onTrayHover;
    // The tray's icons or the apps' attention changed: the kept apps are drawn again.
    void TrayChanged();
    // True while a popup opened from the menu bar is open: a revealed menu bar stays up.
    std::function<bool()> keepShown;

private:
    friend struct MenuBarTestAccess;
    struct Item {
        std::wstring key; // left: "#atrium", "#settings", "#files"; right: "#ime", "#weather", "#bluetooth", ...
        float left = 0, right = 0; // DIP: its content and kPad either side; neighbours abut
        float text = 0;            // the advance of its text (of one value, for the monitors)
        std::wstring motionKey;    // stable across app reordering
    };
    struct AppSlot {
        size_t appIndex = 0;
        std::shared_ptr<const TrayIcon> tray;
    };
    // An app's mark: the circle keyline's height, at most the wide container's width.
    static constexpr float kAppH = design::kIconSmCircle, kAppMaxW = design::kIconWideWidth;
    struct SlotBitmapCache {
        IconImage source, mask, color;
        float width = kAppH, height = kAppH;
        uint64_t version = 0;
    };

    static constexpr UINT kMsgWeather = WM_APP + 1;
    static constexpr UINT kMsgIcons = WM_APP + 2;
    static constexpr UINT kMsgRadio = WM_APP + 3;
    static constexpr UINT kMsgSysMon = WM_APP + 4;
    static constexpr UINT kMsgQuota = WM_APP + 5;
    // DESIGN.md §12: every entry is its content (a mark's ink, a text's advance) with kPad either side,
    // the entries abut (16 between what shows, hover plates touching), kEdge from the screen's edges. Marks
    // are centred on the datum line in the 16 icon box; all text is Body on one baseline, its cap height
    // centred on the same line (kTextShift moves DirectWrite's centred line box there).
    static constexpr float kHeight = design::kMenuBarHeight, kMid = design::kMenuBarDatum, kTextPx = design::kTypeBody;
    static constexpr float kPad = design::kMenuBarItemPad, kEdge = design::kMenuBarEdge, kPairGap = design::kMenuBarPairGap,
                           kGroupGap = design::kMenuBarGroupGap;
    static constexpr float kBox = design::kIconSmBox, kPlateInset = design::kMenuBarPlateInset;
    static constexpr float kTextShift = kTextPx * (design::kFontCap - design::kFontAscent + design::kFontDescent) / 2;
    static constexpr float kTipFontPx = design::kTypeFootnote, kTipPadX = design::kControlTooltipPadX,
                           kTipPadY = (design::kControlTooltipHeight - design::kTypeFootnoteLine) / 2, kTipMinH = design::kControlTooltipHeight,
                           kTipRadius = design::kControlTooltipHeight / 2;

    static void CALLBACK ForegroundEvent(HWINEVENTHOOK, DWORD, HWND, LONG idObject, LONG, DWORD, DWORD);
    static void SyncForegroundHooks();
    bool Message(UINT m, WPARAM w, LPARAM l, LRESULT& result);
    bool HandleAppBarNotice(WPARAM w, LPARAM l);
    bool HandleStateMessage(UINT m, WPARAM w, LPARAM l);
    bool MouseMessage(UINT m, WPARAM w, POINT pt);
    bool TimerMessage(WPARAM w);
    void ScheduleClockTimer();
    void TickNetwork();
    void Paint(Canvas& c);
    void PaintGroup(Canvas& c, const InkField& field, size_t begin, size_t end, InkFade& fade);
    void PaintEntry(Canvas& c, const Item& it, D2D1_COLOR_F ink);
    void PaintNetSpeed(Canvas& c, const Item& it, D2D1_COLOR_F ink);
    // One line box for all text: its baseline is the bar's, whatever the string.
    static void EntryText(Canvas& c, const std::wstring& s, float x, float width, D2D1_COLOR_F color, int align = 0,
                          DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_MEDIUM);
    static void PaintMusicMark(Canvas& c, const MusicBars& bars, float cx, D2D1_COLOR_F ink);
    static void PaintControlMark(Canvas& c, float cx, D2D1_COLOR_F ink);
    void PaintSysMon(Canvas& c, const Item& it, D2D1_COLOR_F ink);
    void PaintQuota(Canvas& c, const Item& it, D2D1_COLOR_F ink);
    void Layout();
    void LayoutMonitors(float& r);
    void PlaceEntry(float& r, std::wstring key, float content, float text = 0); // leftwards from r
    int FindItemIndex(const std::wstring& key) const;
    float PrepareSlot(size_t slot);
    HMONITOR ResolveMonitor(MONITORINFO& mi) const;
    void Place(bool reRegister = false);
    static constexpr UINT_PTR kFinishHideTimer = 0x4D37;
    MenuBarSlideFrame CurrentSlideFrame() const;
    void UpdateShown();
    void FinishHide(bool force = false);
    void UpdateFullscreenStepping();
    void ShowOrRaiseSurface(HWND hwnd, bool wasVisible, bool osVisible);
    void WatchPointer();
    struct CoverScan {
        HWND cover = nullptr;
        HWND lowestProtected = nullptr;
        bool protectedAbove = false;
    };
    CoverScan ScanCoverAbove(bool scanAll = false) const;
    // The auto-hide cover scan: a window filling the monitor (maximized, full-screen or tiled),
    // and with checkOverlap an ordinary window over the bar's strip (menuBarDodge).
    bool ScanMonitorCover(bool checkFill, bool checkOverlap) const;
    void GuardStacking();
    void UpdateAppBar(bool on, bool reRegister = false);
    void ApplyBackdrop();
    void ClearBackdrop();
    void UpdateSources(); // the weather and the radios are read while their entries show
    void WeatherChanged(); // a new reading from the weather source
    void StopRadios();
    void StopSysMon();
    void StopQuota();
    void LoadAppIcons(); // the kept apps' icons, read on the thread pool
    void PruneSlotBitmaps();
    int ItemAt(POINT px) const;
    int MetricAt(const Item& it, float x) const;
    bool SyncAppSlots();
    void BeginAppDropPreview(std::optional<size_t> sourceSlot);
    std::optional<MenuBarDropTarget> TrackAppDropAt(POINT screen, bool external);
    void ResetAppDropPreview();
    void CancelAppDragging();
    bool SettleAppDropForApply(bool appsChanged, bool slotsModeChanged);
    void ApplyKeptApps(const std::vector<PinnedApp>& apps, bool appsChanged, bool slotsModeChanged);
    void ApplyBarWhileOn(bool on, bool visibilityChanged, bool changed, bool iconsChanged, bool settleDrop);
    void StartBar();
    void StopBar();
    bool StartKeptAppDrag(POINT screen);
    bool OnMenuMouseMove(WPARAM w, POINT pt);
    bool OnMenuMouseLeave();
    bool OnMenuLeftDown(POINT pt);
    bool OnMenuLeftUp(POINT pt);
    bool OnMenuRightUp(POINT pt);
    bool AdvanceDragMotion(Canvas& c);
    void LayoutTitles(float& x);
    void LayoutStatusEntries(float& r);
    void LayoutKeptApps(float& r);
    void UpdateDragOffsets(const std::map<std::wstring, float>& oldPositions);
    std::wstring AppMotionKey(size_t slot) const;
    std::shared_ptr<const TrayIcon> TrayForSlot(size_t slot) const;
    // The image a dragged slot shows while it follows the pointer: its tray icon, else the app's own icon.
    std::shared_ptr<const IconImage> DragImageForSlot(size_t slot) const;
    void PaintApp(Canvas& c, size_t slot, float cx, float mid, D2D1_COLOR_F ink);
    void ArmHoverTip();
    void ShowHoverTip();
    void HideHoverTip();
    void UpdateHoverTip();
    std::wstring HoverTipTextFor(size_t itemIndex) const;
    void PressApp(size_t slot, RECT anchor);
    void Press(int index);
    std::wstring Clock() const;
    float TextWidth(const std::wstring& s, bool bold) const; // DIP
    bool Shows(const wchar_t* id) const;

    Surface surface_;
    std::wstring displayOverride_;
    bool ownsSources_ = true;
    bool on_ = false;
    bool shown_ = false; // on screen (not stepped aside for a full-screen app)
    bool steppedAside_ = false;
    bool revealed_ = false;
    bool hasMonitorAbove_ = false;
    MenuBarSlideState slide_;
    HWND shellFullscreenHwnd_ = nullptr;
    EdgeDwellState edgeDwell_;
    ULONGLONG leftAt_ = 0;
    std::map<HWND, std::pair<int, ULONGLONG>> raises_;
    MenuBarStyle style_ = MenuBarStyle::Light; // as chosen
    bool monochrome_ = true;
    MenuBarVisibility visibility_; // when to step aside (never keeps its strip of the screen)
    bool systemLight_ = true;                  // Windows' theme, for MenuBarStyle::System
    MenuBarStyle Look() const { return style_ != MenuBarStyle::System ? style_ : systemLight_ ? MenuBarStyle::Light : MenuBarStyle::Dark; }
    std::vector<std::wstring> shownItems_;
    AppBarStrip appBar_;
    RECT rect_{};    // screen px
    HMONITOR monitor_ = nullptr;
    float scale_ = 1;
    std::vector<Item> items_;
    size_t titleCount_ = 0;
    InkFade titleInk_{.durationMs = kStatusInkFadeMs}, statusInk_{.durationMs = kStatusInkFadeMs};
    int pressed_ = -1; // the entry held down
    float pressX_ = 0; // DIP: where it was let go
    int hover_ = -1;   // the entry under the pointer (a grey plate answers it)
    kit::States states_; // the plates' eased hover and press, by entry key
    bool tracking_ = false;
    POINT appDragStart_{};
    bool appDragArmed_ = false, appDragging_ = false;
    size_t draggedSlot_ = 0, draggedApp_ = 0;
    bool dropPreview_ = false, dropDirty_ = false;
    std::optional<size_t> dropSourceSlot_, dropSourceApp_;
    std::vector<float> dropCenters_;
    std::vector<size_t> dropApps_;
    size_t dropInsert_ = 0;
    std::map<std::wstring, float> dragOffsets_;
    double dragMotionMs_ = 0;
    SystemStatus status_;
    std::wstring ime_;
    std::shared_ptr<MusicFeed> musicFeed_;
    bool musicShown_ = false;
    std::wstring musicTip_;
    MusicBars musicBars_;
    double musicMs_ = 0; // the bars' last step (ClockMs)
    std::wstring clock_;
    winrt::com_ptr<IDWriteFactory> dwrite_; // measuring the titles
    std::unique_ptr<WeatherSource> weatherSource_;
    Weather weather_;
    WeatherLocationOverride weatherLocation_;
    // Bluetooth: read on a worker every little while (the radio APIs block).
    std::thread radioThread_;
    HANDLE radioQuit_ = nullptr;
    bool btPresent_ = false, btOn_ = false;
    // Optional telemetry: polled only while enabled on the owning menu bar.
    NetworkMonitor net_;
    MenuBarNetSpeed netSpeed_;
    std::shared_ptr<const GpuEngines> engines_;
    std::thread sysmonThread_;
    HANDLE sysmonQuit_ = nullptr;
    MenuBarSysMon sysMon_;
    std::thread quotaThread_;
    HANDLE quotaQuit_ = nullptr;
    QuotaReading quota_;
    std::wstring quotaUrl_, quotaToken_, quotaUser_;
    std::shared_ptr<IconPack> iconPack_; // the active pack (shared with the icon reader)
    std::vector<PinnedApp> apps_;
    bool appsRunningOnly_ = false; // a kept app's slot only while it has a live tray icon
    std::vector<std::pair<std::wstring, std::wstring>> appIds_; // appIdentity of each
    std::vector<IconImage> appIcons_; // by apps_, once read (empty meanwhile)
    std::vector<AppSlot> appSlots_;   // expanded slots (N instances -> N slots)
    std::vector<SlotBitmapCache> slotBitmapCache_;
    unsigned iconGen_ = 0; // a new list of apps: icons read anew
    std::unique_ptr<Surface> tooltip_;
    std::wstring hoverTipText_;
    D2D1_SIZE_F hoverTipSize_{};
    int hoverTipItem_ = -1;
};

} // namespace atrium
