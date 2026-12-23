#include "ui/menu_bar.h"

#include "clock.h"
#include "localization.h"
#include "log.h"
#include "motion.h"
#include "posted.h"
#include "render/capture.h"
#include "shell/displays.h"
#include "shell/games.h"
#include "shell/icon_pack.h"
#include "shell/radios.h"
#include "shell/shell_icon.h"
#include "shell/shell_taskbar.h"
#include "shell/system_monitor.h"
#include "shell/tray_model.h"

#include <dwmapi.h>
#include <objbase.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <iterator>
#include <optional>

namespace atrium {

namespace {

constexpr UINT_PTR kClockTimer = 0x4D31, kPointerTimer = 0x4D32, kTipTimer = 0x4D33, kRemoveRetryTimer = 0x4D34, kStackTimer = 0x4D35;
constexpr UINT kPointerMs = 50, kRemoveRetryMs = 1000, kStackMs = 1000;
constexpr DWORD kSysMonMs = 1000, kSysMonWarmupMs = 250;
constexpr ULONGLONG kLeaveMs = 450;
constexpr DWORD kRadioEveryMs = 20000; // Bluetooth turned on or off elsewhere shows within this

std::vector<MenuBar*> g_menuBars; // all live menu bars (UI thread)
HWINEVENTHOOK g_foregroundHooks[2]{}; // shared foreground/move-size hooks across every menu bar

std::optional<MenuBarDragOverlay>& DragOverlay()
{
    static std::optional<MenuBarDragOverlay> overlay;
    return overlay;
}

UINT AppBarNotice()
{
    static const UINT kNotice = RegisterWindowMessageW(L"Atrium.MenuBar.AppBar");
    return kNotice;
}

// Windows' taskbar and Start in light mode (Settings > Personalization > Colors), as the system style follows.
bool SystemUsesLight()
{
    DWORD v = 1, size = sizeof(v);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"SystemUsesLightTheme", RRF_RT_REG_DWORD, nullptr,
                 &v, &size);
    return v != 0;
}

bool AllowRaise(std::map<HWND, std::pair<int, ULONGLONG>>& raises, HWND target)
{
    if (target && (GetWindowLongPtrW(target, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0)
        return true;
    const ULONGLONG now = GetTickCount64();
    for (auto it = raises.begin(); it != raises.end();)
        it = (now - it->second.second > 10000 || !IsWindow(it->first)) ? raises.erase(it) : std::next(it);
    auto& count = raises.try_emplace(target, 0, now).first->second;
    return ++count.first <= 4;
}

} // namespace

bool MenuBarAnimationsEnabled()
{
    BOOL enabled = TRUE;
    return !SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &enabled, 0) || enabled;
}

MenuBarDragOverlay::MenuBarDragOverlay(HINSTANCE instance) : surface_(instance, L"Atrium MenuBar Drag", false, 0, false, true)
{
    surface_.SetGlassless(true);
    surface_.SetRadius(0);
    surface_.paint = [this](Canvas& c) {
        constexpr float kSide = 38, kIcon = 22;
        const bool light = SystemUsesLight();
        c.halo = false;
        const D2D1_RECT_F bounds = D2D1::RectF(0, 0, kSide, kSide);
        c.Fill(bounds, 9, light ? D2D1::ColorF(0xF8F8F8, 0.94f) : D2D1::ColorF(0x282828, 0.94f));
        c.Stroke(bounds, 9, light ? D2D1::ColorF(0x000000, 0.16f) : D2D1::ColorF(0xFFFFFF, 0.22f), 1);
        const D2D1_RECT_F at = D2D1::RectF((kSide - kIcon) / 2, (kSide - kIcon) / 2, (kSide + kIcon) / 2, (kSide + kIcon) / 2);
        const float dark = light ? 1.f : 0.f;
        const float useInked = !inked_ ? 0.f : inkedOnLight_ ? dark : 1 - dark;
        if (image_ && useInked < 0.999f)
            c.Image(L"menubar-drag|normal", *image_, at, 1 - useInked);
        if (inked_ && useInked > 0.001f)
            c.Image(L"menubar-drag|inked", *inked_, at, useInked);
    };
    surface_.message = [this](UINT m, WPARAM w, LPARAM, LRESULT& result) {
        if (m != WM_TIMER || w != kDropTimer)
            return false;
        result = 0;
        if (!dropping_)
            return true;
        const float t = float(std::clamp((ClockMs() - dropStarted_) / kDropMs, 0.0, 1.0));
        const float k = motion::EaseOut(t);
        Place(POINT{LONG(std::lround(dropFrom_.x + (dropTo_.x - dropFrom_.x) * k)), LONG(std::lround(dropFrom_.y + (dropTo_.y - dropFrom_.y) * k))});
        if (t >= 1) {
            KillTimer(surface_.Hwnd(), kDropTimer);
            dropping_ = false;
            surface_.Hide(false);
        }
        return true;
    };
}

void MenuBarDragOverlay::Place(POINT center)
{
    center_ = center;
    const float scale = PopupScale(RECT{center.x, center.y, center.x + 1, center.y + 1});
    const int size = std::max(1, int(std::lround(38 * scale)));
    const RECT rect{center.x - size / 2, center.y - size / 2, center.x - size / 2 + size, center.y - size / 2 + size};
    if (surface_.Visible())
        surface_.Move(rect);
    else
        surface_.Show(rect, false, center, false);
}

void MenuBarDragOverlay::Show(const TrayIcon& icon, POINT center)
{
    KillTimer(surface_.Hwnd(), kDropTimer);
    dropping_ = false;
    image_ = icon.image;
    inked_ = icon.inked;
    inkedOnLight_ = icon.inkedOnLight;
    surface_.ForgetImage(L"menubar-drag|normal");
    surface_.ForgetImage(L"menubar-drag|inked");
    Place(center);
    surface_.Invalidate();
}

void MenuBarDragOverlay::Move(POINT center)
{
    if (dropping_)
        return;
    Place(center);
}

void MenuBarDragOverlay::Drop(POINT center)
{
    if (!surface_.Visible())
        return;
    if (!MenuBarAnimationsEnabled()) {
        Place(center);
        surface_.Hide(false);
        return;
    }
    dropFrom_ = center_;
    dropTo_ = center;
    dropStarted_ = ClockMs();
    dropping_ = true;
    SetTimer(surface_.Hwnd(), kDropTimer, 16, nullptr);
}

void MenuBarDragOverlay::Cancel()
{
    KillTimer(surface_.Hwnd(), kDropTimer);
    dropping_ = false;
    surface_.Hide(false);
}

MenuBarDragOverlay& SharedMenuBarDragOverlay()
{
    auto& overlay = DragOverlay();
    if (!overlay)
        overlay.emplace(GetModuleHandleW(nullptr));
    return *overlay;
}

MenuBar::MenuBar(HINSTANCE instance, std::wstring display, bool ownsSources)
    : surface_(instance, L"Atrium Menu Bar", false, 0),
      displayOverride_(std::move(display)),
      ownsSources_(ownsSources)
{
    g_menuBars.push_back(this);
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(dwrite_.put()));
    surface_.SetGlassless(true);
    surface_.SetRadius(0);
    surface_.paint = [this](Canvas& c) { Paint(c); };
    surface_.message = [this](UINT m, WPARAM w, LPARAM l, LRESULT& r) { return Message(m, w, l, r); };

    // Non-activatable (WS_EX_NOACTIVATE), click-through tooltip for kept-app / multi-instance hover.
    tooltip_ = std::make_unique<Surface>(instance, L"Atrium MenuBar Tooltip", false, 6.f, false, true);
    tooltip_->SetGlassless(true);
    tooltip_->SetRadius(kTipRadius);
    tooltip_->paint = [this](Canvas& c) {
        const bool light = Look() == MenuBarStyle::Light;
        const D2D1_RECT_F bounds = D2D1::RectF(0, 0, hoverTipSize_.width, hoverTipSize_.height);
        kit::Tooltip(c, Theme::For(light), bounds, hoverTipText_);
    };
}

MenuBar::~MenuBar()
{
    on_ = false;
    if (appDragging_ || appDragArmed_ || dropPreview_)
        CancelAppDragging();
    std::erase(g_menuBars, this);
    // A drop animation may still own a Surface. Release it before the UI
    // thread's render caches are destroyed, even if its timer never fires.
    if (g_menuBars.empty())
        DragOverlay().reset();
    SyncForegroundHooks();
    if (surface_.Hwnd() && GetCapture() == surface_.Hwnd())
        ReleaseCapture();
    HideHoverTip();
    tooltip_.reset();
    StopRadios();
    StopSysMon();
    StopQuota();
    net_.SetActive(false);
    weatherSource_.reset();
    appBar_.Release(surface_.Hwnd(), kRemoveRetryTimer, kRemoveRetryMs, true);
}

void MenuBar::SyncForegroundHooks()
{
    const bool anyOn = std::ranges::any_of(g_menuBars, [](const MenuBar* bar) { return bar->on_; });
    if (anyOn) {
        const DWORD evs[] = {EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_MOVESIZEEND};
        for (int i = 0; i < 2; ++i)
            if (!g_foregroundHooks[i])
                g_foregroundHooks[i] =
                    SetWinEventHook(evs[i], evs[i], nullptr, &MenuBar::ForegroundEvent, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
        return;
    }
    for (HWINEVENTHOOK& h : g_foregroundHooks) {
        if (h) {
            UnhookWinEvent(h);
            h = nullptr;
        }
    }
}

bool MenuBar::SetDisplayOverride(std::wstring display)
{
    if (display == displayOverride_)
        return false;
    displayOverride_ = std::move(display);
    return true;
}

void MenuBar::Apply(bool on, MenuBarStyle style, const std::vector<std::wstring>& items, const std::vector<PinnedApp>& apps, bool monochrome,
                    const MenuBarVisibility& visibility, bool appsRunningOnly)
{
    const bool iconsChanged = monochrome_ != monochrome;
    if (iconsChanged) {
        monochrome_ = monochrome;
        // Invalidate the slot contents, keeping app identities and the shell images already loaded.
        for (auto& cache : slotBitmapCache_)
            cache = {};
    }
    const bool visibilityChanged = visibility_ != visibility;
    visibility_ = visibility;
    const bool appsChanged = apps != apps_;
    const bool slotsModeChanged = appsRunningOnly != appsRunningOnly_;
    const bool settleDrop = SettleAppDropForApply(appsChanged, slotsModeChanged);
    const bool changed = style != style_ || items != shownItems_ || appsChanged || slotsModeChanged;
    style_ = style;
    if (style_ == MenuBarStyle::System)
        systemLight_ = SystemUsesLight();
    shownItems_ = items;
    appsRunningOnly_ = appsRunningOnly;
    ApplyKeptApps(apps, appsChanged, slotsModeChanged);
    if (on == on_) {
        if (on && appsChanged)
            LoadAppIcons();
        ApplyBarWhileOn(on, visibilityChanged, changed, iconsChanged, settleDrop);
        return;
    }
    on_ = on;
    if (on) {
        StartBar();
        return;
    }
    StopBar();
}

bool MenuBar::SettleAppDropForApply(bool appsChanged, bool slotsModeChanged)
{
    if ((appsChanged || slotsModeChanged) && (appDragging_ || appDragArmed_))
        CancelAppDragging();
    const bool settleDrop = dropDirty_ || (appsChanged && dropPreview_);
    if (appsChanged && dropPreview_)
        ResetAppDropPreview();
    dropDirty_ = false;
    return settleDrop;
}

void MenuBar::ApplyKeptApps(const std::vector<PinnedApp>& apps, bool appsChanged, bool slotsModeChanged)
{
    if (appsChanged) {
        apps_ = apps;
        appIds_.clear();
        for (const PinnedApp& app : apps_)
            appIds_.push_back(appIdentity ? appIdentity(app) : std::pair<std::wstring, std::wstring>{});
        appIcons_.clear();
        ++iconGen_;
        SyncAppSlots();
    } else if (slotsModeChanged) {
        SyncAppSlots();
    }
}

void MenuBar::ApplyBarWhileOn(bool on, bool visibilityChanged, bool changed, bool iconsChanged, bool settleDrop)
{
    if (!on_ && appBar_.Active())
        UpdateAppBar(false);
    if (on && visibilityChanged) {
        UpdateAppBar(true, false); // never keeps its strip; fullscreen and always release it
        UpdateShown();             // step aside or come back under the new rule at once
    }
    if (on && (changed || settleDrop)) {
        UpdateSources();
        ApplyBackdrop();
    }
    if (on && (changed || iconsChanged)) {
        Layout();
        surface_.Invalidate();
    }
}

void MenuBar::StartBar()
{
    surface_.SetRegion({});
    // A full-screen app coming to the front: the bar steps aside (UpdateShown).
    SyncForegroundHooks();
    clock_ = Clock();
    UpdateSources();
    Place();
    ScheduleClockTimer();
    SetTimer(surface_.Hwnd(), kStackTimer, kStackMs, nullptr);
    Log(L"menubar: on (%s%s)", style_ == MenuBarStyle::System ? L"system, " : L"",
        Look() == MenuBarStyle::Dark        ? L"dark" :
        Look() == MenuBarStyle::Transparent ? L"transparent" :
                                              L"light");
}

void MenuBar::StopBar()
{
    SyncForegroundHooks();
    if (dropPreview_ || dropDirty_)
        CancelAppDrop();
    KillTimer(surface_.Hwnd(), kClockTimer);
    KillTimer(surface_.Hwnd(), kStackTimer);
    KillTimer(surface_.Hwnd(), kPointerTimer);
    KillTimer(surface_.Hwnd(), kFinishHideTimer);
    if (GetCapture() == surface_.Hwnd())
        ReleaseCapture();
    HideHoverTip();
    if (onTrayHover)
        onTrayHover(nullptr, {});
    steppedAside_ = revealed_ = false;
    slide_.ResetHidden();
    edgeDwell_.Reset();
    leftAt_ = 0;
    hover_ = pressed_ = -1;
    tracking_ = false;
    raises_.clear();
    UpdateSources();
    ClearBackdrop();
    // The AppBar HWND survives removal. Even if Explorer shows it again
    // during a work-area change, it must not show or cover other apps.
    surface_.SetRegionNone();
    UpdateAppBar(false);
    surface_.Hide(false);
    shown_ = false;
    Log(L"menubar: off");
}

// The forecast is fetched, and the radios read, only while the owning bar shows their entries.
void MenuBar::UpdateSources()
{
    if (!ownsSources_)
        return;
    const bool weather = on_ && Shows(L"weather");
    if (weather && !weatherSource_) {
        weatherSource_ = std::make_unique<WeatherSource>(surface_.Hwnd(), kMsgWeather);
        weatherSource_->SetLocation(weatherLocation_);
        weather_ = weatherSource_->Latest(); // the last one kept, until the first fetch
        if (onWeatherChanged)
            onWeatherChanged(weather_);
        weatherSource_->SetActive(true);
    } else if (!weather && weatherSource_) {
        weatherSource_.reset();
    }
    const bool radios = on_ && Shows(L"bluetooth");
    if (radios && !radioThread_.joinable()) {
        radioQuit_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        radioThread_ = std::thread([hwnd = surface_.Hwnd(), quit = radioQuit_] {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            do {
                const RadioState r = QueryRadios();
                PostMessageW(hwnd, kMsgRadio, r.btPresent, r.btOn);
            } while (WaitForSingleObject(quit, kRadioEveryMs) == WAIT_TIMEOUT);
            winrt::uninit_apartment();
        });
    } else if (!radios) {
        StopRadios();
    }
    const bool netspeed = on_ && Shows(L"netspeed");
    if (netspeed != net_.Active()) {
        net_.SetActive(netspeed);
        if (netspeed) {
            net_.Sample();
            netSpeed_ = {net_.UpBps(), net_.DownBps(), net_.Linked()};
        } else {
            netSpeed_ = {};
        }
        if (onNetSpeedChanged)
            onNetSpeedChanged(netSpeed_);
    }
    const bool sysmon = on_ && Shows(L"sysmon");
    if (sysmon && !sysmonThread_.joinable()) {
        sysMon_ = {};
        if (MEMORYSTATUSEX ms{sizeof(ms)}; GlobalMemoryStatusEx(&ms))
            sysMon_.ram = std::clamp(int(ms.dwMemoryLoad), 0, 100);
        if (onSysMonChanged)
            onSysMonChanged(sysMon_);
        sysmonQuit_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        auto monitor = std::make_unique<SystemMonitor>();
        engines_ = monitor->Engines();
        sysmonThread_ = std::thread([hwnd = surface_.Hwnd(), quit = sysmonQuit_, monitor = std::move(monitor)] {
            monitor->Prime();
            DWORD waitMs = kSysMonWarmupMs;
            while (WaitForSingleObject(quit, waitMs) == WAIT_TIMEOUT) {
                const SystemUsage u = monitor->Sample();
                PostMessageW(hwnd, kMsgSysMon, WPARAM((u.cpuPercent & 0xFF) | ((u.ramPercent & 0xFF) << 8)), LPARAM(u.gpuPercent));
                waitMs = kSysMonMs;
            }
        });
    } else if (!sysmon) {
        StopSysMon();
    }
    const bool quota = on_ && Shows(L"quota");
    if (quota) {
        if (!quotaThread_.joinable() && !quotaUrl_.empty()) {
            quota_ = {};
            if (onQuotaChanged)
                onQuotaChanged(quota_);
            quotaQuit_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            quotaThread_ = std::thread([hwnd = surface_.Hwnd(), quit = quotaQuit_, url = quotaUrl_, token = quotaToken_, user = quotaUser_] {
                for (;;) {
                    QuotaReading next;
                    if (QuotaAccount account; ParseQuotaAccount(FetchQuotaBody(url, token, user, quit), account)) {
                        next.ok = true;
                        next.credits = account.quota / kQuotaCreditsPerUnit;
                        next.usedCredits = account.usedQuota / kQuotaCreditsPerUnit;
                        next.displayName = account.displayName;
                        next.username = account.username;
                        next.group = account.group;
                        next.deptName = account.deptName;
                    }
                    if (WaitForSingleObject(quit, 0) == WAIT_OBJECT_0)
                        break;
                    PostOwned(hwnd, kMsgQuota, 0, std::make_unique<QuotaReading>(next));
                    if (WaitForSingleObject(quit, kQuotaPollMs) == WAIT_OBJECT_0)
                        break;
                }
            });
        }
    } else {
        StopQuota();
        if (quota_.ok || quota_.credits != 0) {
            quota_ = {};
            if (onQuotaChanged)
                onQuotaChanged(quota_);
        }
    }
}

// Read off the UI thread (the shell blocks), at the size the bar shows them on its display.
void MenuBar::LoadAppIcons()
{
    const HWND hwnd = surface_.Hwnd();
    if (apps_.empty() || !hwnd)
        return;
    appIcons_.resize(apps_.size());
    struct IconJob {
        unsigned gen = 0;
        HWND hwnd = nullptr;
        int px = 16;
        std::vector<std::wstring> names;
        std::vector<IconPackIdentity> identities; // the kept apps, as an icon pack knows them
        std::shared_ptr<IconPack> pack;            // the active pack, kept alive while the job runs
    };
    auto job = std::make_unique<IconJob>();
    job->gen = iconGen_;
    job->hwnd = hwnd;
    job->px = std::max(96, int(std::lround(kAppH * scale_)));
    job->pack = iconPack_;
    job->names.reserve(apps_.size());
    job->identities.reserve(apps_.size());
    for (size_t i = 0; i < apps_.size(); ++i) {
        const PinnedApp& app = apps_[i];
        job->names.push_back(!app.path.empty() ? app.path : L"shell:AppsFolder\\" + app.aumid);
        IconPackIdentity identity;
        identity.aumid = app.aumid;
        identity.exePath = i < appIds_.size() ? appIds_[i].first : std::wstring{};
        identity.path = app.path;
        identity.name = app.name;
        job->identities.push_back(std::move(identity));
    }
    auto cb = [](PTP_CALLBACK_INSTANCE, PVOID ctx) {
        std::unique_ptr<IconJob> req(static_cast<IconJob*>(ctx));
        if (!IsWindow(req->hwnd))
            return;
        const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        auto icons = std::make_unique<std::vector<IconImage>>(req->names.size());
        for (size_t i = 0; i < req->names.size(); ++i) {
            if (!IsWindow(req->hwnd))
                break;
            // The pack's picture first; an app it does not know keeps its Windows icon.
            if (req->pack) {
                const std::wstring file = req->pack->FileFor(req->identities[i]);
                if (!file.empty())
                    (*icons)[i] = req->pack->Image(file, req->px);
            }
            if ((*icons)[i].Empty())
                LoadShellImage(req->names[i], req->px, (*icons)[i]);
        }
        if (SUCCEEDED(com))
            CoUninitialize();
        if (IsWindow(req->hwnd))
            PostOwned(req->hwnd, kMsgIcons, WPARAM(req->gen), std::move(icons));
    };
    if (TrySubmitThreadpoolCallback(cb, job.get(), nullptr)) {
        [[maybe_unused]] IconJob* raw = job.release();
    }
}

void MenuBar::SetIconPack(std::shared_ptr<IconPack> pack)
{
    if (pack == iconPack_)
        return;
    iconPack_ = std::move(pack);
    if (apps_.empty())
        return;
    // The kept apps' icons are read anew; the old ones stay until the new ones arrive.
    ++iconGen_;
    if (on_)
        LoadAppIcons();
    else
        appIcons_.clear();
}

void MenuBar::StopRadios()
{
    if (!radioThread_.joinable())
        return;
    SetEvent(radioQuit_);
    radioThread_.join();
    CloseHandle(radioQuit_);
    radioQuit_ = nullptr;
}

void MenuBar::StopSysMon()
{
    if (!sysmonThread_.joinable())
        return;
    SetEvent(sysmonQuit_);
    sysmonThread_.join();
    engines_.reset();
    CloseHandle(sysmonQuit_);
    sysmonQuit_ = nullptr;
}

void MenuBar::SetQuotaConfig(const std::wstring& url, const std::wstring& token, const std::wstring& user)
{
    if (url == quotaUrl_ && token == quotaToken_ && user == quotaUser_)
        return;
    quotaUrl_ = url;
    quotaToken_ = token;
    quotaUser_ = user;
    StopQuota();
    quota_ = {};
    if (onQuotaChanged)
        onQuotaChanged(quota_);
    if (on_ && ownsSources_)
        UpdateSources();
}

void MenuBar::StopQuota()
{
    if (!quotaThread_.joinable())
        return;
    SetEvent(quotaQuit_);
    quotaThread_.join();
    CloseHandle(quotaQuit_);
    quotaQuit_ = nullptr;
}

void MenuBar::RefreshDisplays()
{
    if (on_)
        Place();
    else if (appBar_.Active())
        UpdateAppBar(false);
}

void MenuBar::OnTaskbarCreated()
{
    if (!on_) {
        if (appBar_.Active())
            UpdateAppBar(false);
        return;
    }
    appBar_.MarkNeedsReRegister();
    Place(true);
}

void MenuBar::WeatherChanged()
{
    if (weatherSource_)
        weather_ = weatherSource_->Latest();
    if (onWeatherChanged)
        onWeatherChanged(weather_);
    if (on_) {
        Layout();
        surface_.Invalidate();
    }
}

void MenuBar::SetWeatherLocation(const WeatherLocationOverride& location)
{
    if (location == weatherLocation_)
        return;
    weatherLocation_ = location;
    if (weatherSource_) {
        weatherSource_->SetLocation(weatherLocation_);
        weather_ = weatherSource_->Latest();
        if (onWeatherChanged)
            onWeatherChanged(weather_);
        if (on_) {
            Layout();
            surface_.Invalidate();
        }
    }
}

void MenuBar::ReloadLanguage()
{
    if (weatherSource_)
        weatherSource_->Refresh();
    if (!on_)
        return;
    clock_ = Clock();
    ScheduleClockTimer();
    Layout();
    surface_.Invalidate();
}

void CALLBACK MenuBar::ForegroundEvent(HWINEVENTHOOK, DWORD, HWND, LONG idObject, LONG, DWORD, DWORD)
{
    if (idObject != OBJID_WINDOW)
        return;
    const std::vector<MenuBar*> bars = g_menuBars;
    for (MenuBar* bar : bars) {
        if (std::ranges::find(g_menuBars, bar) != g_menuBars.end() && bar->on_) {
            bar->UpdateShown();
            bar->GuardStacking();
        }
    }
}

HMONITOR MenuBar::ResolveMonitor(MONITORINFO& mi) const
{
    auto valid = [&](HMONITOR m) {
        mi = {sizeof(mi)};
        return m && GetMonitorInfoW(m, &mi) && !IsRectEmpty(&mi.rcMonitor);
    };
    if (!displayOverride_.empty()) {
        const auto displays = ConnectedDisplays();
        const auto it = std::ranges::find_if(displays, [&](const DisplayInfo& d) { return d.id == displayOverride_; });
        if (it != displays.end() && valid(it->monitor))
            return it->monitor;
        if (!ownsSources_)
            return nullptr;
    }
    HMONITOR primary = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    return valid(primary) ? primary : nullptr;
}

void MenuBar::Place(bool reRegister)
{
    if (!on_)
        return;
    MONITORINFO mi{sizeof(mi)};
    HMONITOR monitor = ResolveMonitor(mi);
    if (!monitor) {
        monitor_ = nullptr;
        hasMonitorAbove_ = false;
        shown_ = false;
        FinishHide(true);
        UpdateAppBar(false);
        return;
    }
    const HMONITOR prevMonitor = monitor_;
    const float prevScale = scale_;
    monitor_ = monitor;
    scale_ = PopupScale(mi.rcMonitor);
    rect_ = RECT{mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right, mi.rcMonitor.top + LONG(std::lround(kHeight * scale_))};
    hasMonitorAbove_ = HasDisplayAbove(ConnectedDisplays(), monitor_, rect_);
    // While disabled we only track pins. Read their icons once, at the actual display scale.
    if (!apps_.empty() && (appIcons_.empty() || scale_ != prevScale)) {
        for (auto& cache : slotBitmapCache_)
            cache = {};
        ++iconGen_;
        appIcons_.clear();
        LoadAppIcons();
    }
    const bool monitorChanged = prevMonitor != nullptr && prevMonitor != monitor_;
    if (monitorChanged) {
        if (appBar_.Active())
            UpdateAppBar(false);
        steppedAside_ = revealed_ = false;
        edgeDwell_.Reset();
        leftAt_ = 0;
        KillTimer(surface_.Hwnd(), kPointerTimer);
    }
    UpdateAppBar(true, reRegister || monitorChanged);
    Layout();
    shown_ = false; // placed anew: UpdateShown shows it there
    UpdateShown();
}

namespace {

bool IsShellFullscreenCandidate(HWND root, HMONITOR monitor)
{
    if (!root || !monitor || !IsWindow(root) || !IsWindowVisible(root) || IsIconic(root) || IsCloakedWindow(root))
        return false;
    DWORD pid = 0;
    if (!GetWindowThreadProcessId(root, &pid) || pid == GetCurrentProcessId() || IsShellChromeWindow(root))
        return false;
    const LONG_PTR ex = GetWindowLongPtrW(root, GWL_EXSTYLE);
    if (IsClickThroughLayered(ex))
        return false;
    if (!(ex & WS_EX_APPWINDOW) && (ex & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)))
        return false;
    RECT r{};
    return MonitorFromWindow(root, MONITOR_DEFAULTTONULL) == monitor && GetWindowRect(root, &r) && CoversMonitor(root, r);
}

} // namespace

void MenuBar::UpdateFullscreenStepping()
{
    if (!on_ || !monitor_) {
        steppedAside_ = revealed_ = false;
        shellFullscreenHwnd_ = nullptr;
        edgeDwell_.Reset();
        leftAt_ = 0;
        KillTimer(surface_.Hwnd(), kPointerTimer);
        return;
    }
    if (shellFullscreenHwnd_) {
        HWND fg = GetForegroundWindow();
        HWND root = fg ? GetAncestor(fg, GA_ROOT) : nullptr;
        if (root != shellFullscreenHwnd_ || !IsShellFullscreenCandidate(shellFullscreenHwnd_, monitor_))
            shellFullscreenHwnd_ = nullptr;
    }
    // As the taskbar's autoHide: "always" never shows without the edge, "fullscreen" steps aside
    // for a maximized, tiled or full-screen window on this display, "never" keeps its strip and
    // only a full-screen app (or, with menuBarFullscreenHide off, a game or exclusive app) takes it.
    const std::wstring& mode = visibility_.autoHide;
    const bool dodge = visibility_.dodge && mode != L"always";
    bool fs = false;
    if (mode == L"always") {
        fs = true;
    } else if (mode == L"fullscreen") {
        fs = GameInFront(monitor_) || shellFullscreenHwnd_ != nullptr || ScanMonitorCover(true, dodge);
    } else if (visibility_.fullscreenHide) {
        fs = FullScreenInFront(monitor_) || shellFullscreenHwnd_ != nullptr || (dodge && ScanMonitorCover(false, true));
    } else {
        fs = GameOrExclusiveInFront(monitor_) || (dodge && ScanMonitorCover(false, true));
    }
    if (fs != steppedAside_) {
        steppedAside_ = fs;
        if (steppedAside_) {
            SetTimer(surface_.Hwnd(), kPointerTimer, kPointerMs, nullptr);
        } else {
            KillTimer(surface_.Hwnd(), kPointerTimer);
            revealed_ = false;
            edgeDwell_.Reset();
            leftAt_ = 0;
        }
    }
    if (steppedAside_ && revealed_ && BlocksEdgeReveal(monitor_)) {
        revealed_ = false;
        leftAt_ = 0;
    }
}

MenuBarSlideFrame MenuBar::CurrentSlideFrame() const { return slide_.Frame(rect_, Look() == MenuBarStyle::Transparent, hasMonitorAbove_); }

void MenuBar::ShowOrRaiseSurface(HWND hwnd, bool wasVisible, bool osVisible)
{
    const MenuBarSlideFrame frame = CurrentSlideFrame();
    if (frame.reserveFullBuffer)
        surface_.ReserveResize(D2D1::SizeF(float(rect_.right - rect_.left) / scale_, kHeight));
    const RECT target = frame.windowRect;
    const CoverScan scan = ScanCoverAbove(!wasVisible || !osVisible);
    if (wasVisible && osVisible) {
        surface_.Move(target, true);
        if ((revealed_ || (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) && !scan.protectedAbove)
            surface_.RaiseTopmost();
        return;
    }
    if (wasVisible && !osVisible)
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    if (scan.lowestProtected)
        SetWindowPos(hwnd, scan.lowestProtected, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    if (wasVisible) {
        surface_.Move(target, scan.protectedAbove);
        if (!scan.protectedAbove)
            surface_.RaiseTopmost();
    } else {
        surface_.Show(target, false, POINT{(rect_.left + rect_.right) / 2, rect_.top}, false, !scan.protectedAbove);
    }
}

void MenuBar::FinishHide(bool force)
{
    if (HWND hwnd = surface_.Hwnd())
        KillTimer(hwnd, kFinishHideTimer);
    if (!force && (shown_ || !slide_.retracting))
        return;
    slide_.ResetHidden();
    ClearBackdrop();
    surface_.ReserveResize(D2D1::SizeF());
    surface_.Hide(false);
    if (on_)
        surface_.SetRegion({});
    else
        surface_.SetRegionNone();
}

void MenuBar::UpdateShown()
{
    UpdateFullscreenStepping();
    const bool want = on_ && monitor_ && (!steppedAside_ || revealed_);
    const HWND hwnd = surface_.Hwnd();
    const bool osVisible = hwnd && IsWindowVisible(hwnd) && !IsIconic(hwnd);
    if (want == shown_ && (!want ? (!surface_.Visible() || slide_.retracting) : (surface_.Visible() && osVisible && !slide_.retracting)))
        return;
    shown_ = want;
    if (!want) {
        if (hwnd && GetCapture() == hwnd)
            ReleaseCapture();
        HideHoverTip();
        if (onTrayHover)
            onTrayHover(nullptr, {});
        hover_ = pressed_ = -1;
        tracking_ = false;
        if (!surface_.Visible()) {
            FinishHide(true);
            return;
        }
        if (slide_.retracting)
            return;
        slide_.BeginHide(ClockMs());
        if (hwnd)
            SetTimer(hwnd, kFinishHideTimer, UINT(MenuBarSlideState::kSlideOutMs) + 80, nullptr);
        surface_.Invalidate();
        HWND fg = GetForegroundWindow();
        HWND root = fg ? GetAncestor(fg, GA_ROOT) : nullptr;
        wchar_t cls[64] = {};
        if (root)
            GetClassNameW(root, cls, 64);
        Log(L"menubar: steps aside (autoHide=%s; shell=%p fg=%p cls=%s)", visibility_.autoHide.c_str(), shellFullscreenHwnd_, root, cls);
        return;
    }
    if (hwnd)
        KillTimer(hwnd, kFinishHideTimer);
    const bool wasHidden = !surface_.Visible();
    const bool animateIn = wasHidden || slide_.retracting;
    if (animateIn) {
        if (wasHidden)
            slide_.ResetHidden();
        slide_.BeginShow(ClockMs(), true);
    } else if (slide_.value < 0.999f) {
        slide_.BeginShow(ClockMs(), false);
    }
    ShowOrRaiseSurface(hwnd, surface_.Visible(), osVisible);
    ApplyBackdrop();
    surface_.Invalidate();
}

void MenuBar::WatchPointer()
{
    if (!on_ || !monitor_ || !steppedAside_) {
        edgeDwell_.Reset();
        KillTimer(surface_.Hwnd(), kPointerTimer);
        return;
    }
    POINT p{};
    if (!GetCursorPos(&p))
        return;
    const int summonPx = EdgeSummonThicknessPx(RemoteVisible(), scale_);
    const ULONGLONG now = GetTickCount64();
    if (!revealed_) {
        MONITORINFO mi{sizeof(mi)};
        const bool inZone = GetMonitorInfoW(monitor_, &mi) && p.x >= mi.rcMonitor.left && p.x < mi.rcMonitor.right && p.y >= mi.rcMonitor.top &&
                            p.y < mi.rcMonitor.top + summonPx;
        if (!inZone) {
            edgeDwell_.Reset();
            return;
        }
        bool requireDwell = false;
        if (!AllowsMouseEdgeSummon(monitor_, &requireDwell)) {
            edgeDwell_.Reset();
            return;
        }
        const EdgeSummonVerdict verdict = requireDwell ? EdgeSummonVerdict::Dwell : EdgeSummonVerdict::Immediate;
        if (!EdgeDwellSatisfied(verdict, edgeDwell_, now))
            return;
        edgeDwell_.Reset();
        revealed_ = true;
        leftAt_ = 0;
        UpdateShown();
        return;
    }
    edgeDwell_.Reset();
    if (BlocksEdgeReveal(monitor_)) {
        revealed_ = false;
        leftAt_ = 0;
        UpdateShown();
        return;
    }
    RECT zone = rect_;
    zone.bottom += LONG(std::lround(8.f * scale_));
    if (PtInRect(&zone, p) || (keepShown && keepShown())) {
        leftAt_ = 0;
        return;
    }
    if (!leftAt_)
        leftAt_ = now;
    else if (now - leftAt_ >= kLeaveMs) {
        revealed_ = false;
        leftAt_ = 0;
        UpdateShown();
    }
}

MenuBar::CoverScan MenuBar::ScanCoverAbove(bool scanAll) const
{
    CoverScan scan;
    if (!monitor_ || GameInFront(monitor_)) {
        scan.protectedAbove = monitor_ != nullptr;
        return scan;
    }
    const DWORD selfPid = GetCurrentProcessId();
    const HWND fg = GetForegroundWindow();
    const HWND selfHwnd = surface_.Hwnd();
    for (HWND w = GetTopWindow(nullptr); w; w = GetWindow(w, GW_HWNDNEXT)) {
        if (!scanAll && w == selfHwnd)
            break;
        if (w == selfHwnd || !IsWindowVisible(w) || IsIconic(w))
            continue;
        DWORD pid = 0;
        GetWindowThreadProcessId(w, &pid);
        if (pid == selfPid || IsCloakedWindow(w))
            continue;
        const LONG_PTR ex = GetWindowLongPtrW(w, GWL_EXSTYLE);
        if (IsClickThroughLayered(ex))
            continue;
        wchar_t cls[96] = {};
        GetClassNameW(w, cls, 96);
        // #370-3a: Progman/WorkerW (e.g. raised during Show Desktop Win+D) never cover MenuBar as
        // protected overlays; MenuBar must raise above the desktop.
        if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0) {
            if (!scanAll && !scan.cover)
                scan.cover = w;
            continue;
        }
        if (scanAll && !(ex & WS_EX_TOPMOST))
            continue;
        RECT r{}, overlap{};
        if (!GetWindowRect(w, &r) || !IntersectRect(&overlap, &r, &rect_))
            continue;
        const bool coversMon = CoversMonitor(w, r);
        const LONG_PTR style = GetWindowLongPtrW(w, GWL_STYLE);
        const bool allowlistedTopmost = revealed_ && (ex & WS_EX_TOPMOST) && coversMon && IsEdgeSummonAllowlistedWindow(w);
        // When the bar stays over a full-screen app (menuBarFullscreenHide off) it is no protected cover.
        const bool fgFullscreen =
            visibility_.fullscreenHide && !revealed_ && fg && (w == fg || GetWindow(w, GW_OWNER) == fg) && coversMon && !IsShellChromeWindow(w);
        const bool isProtected = ((ex & WS_EX_TOPMOST) && coversMon && !allowlistedTopmost) || fgFullscreen || IsGameWindow(w) ||
                                 IsRemoteDesktopConnectionBarClass(cls) ||
                                 ShouldIgnoreTopmostOverlayWindow(cls, style, ex, fg && w == fg, fg && GetWindow(w, GW_OWNER) == fg, coversMon);
        if (isProtected) {
            scan.protectedAbove = true;
            scan.lowestProtected = w;
        } else if (!scan.cover) {
            scan.cover = w;
        }
    }
    return scan;
}

// The auto-hide cover scan, as the taskbar's: any ordinary window on this display that fills it
// (maximized, full-screen or snapped tiles together), and with checkOverlap any over the strip.
bool MenuBar::ScanMonitorCover(bool checkFill, bool checkOverlap) const
{
    if (!monitor_ || (!checkFill && !checkOverlap))
        return false;
    MONITORINFO mi{sizeof(mi)};
    if (checkFill && !GetMonitorInfoW(monitor_, &mi))
        return false;
    std::vector<RECT> tiles;
    const DWORD selfPid = GetCurrentProcessId();
    for (HWND w = GetTopWindow(nullptr); w; w = GetWindow(w, GW_HWNDNEXT)) {
        if (ShouldSkipCoverWindow(w, selfPid))
            continue;
        const LONG_PTR ex = GetWindowLongPtrW(w, GWL_EXSTYLE);
        if ((ex & WS_EX_TRANSPARENT) && (ex & WS_EX_LAYERED))
            continue;
        const bool nonAppTransient = !(ex & WS_EX_APPWINDOW) && ((ex & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) || GetWindow(w, GW_OWNER));
        if (checkOverlap && !nonAppTransient) {
            RECT r{};
            if (TryGetWindowExtendedOrRect(w, r)) {
                r = EffectiveDodgeBounds(w, r);
                RECT overlap{};
                if (IntersectRect(&overlap, &r, &rect_) && overlap.right > overlap.left && overlap.bottom > overlap.top)
                    return true;
            }
        }
        if (checkFill && !nonAppTransient && WindowCoversMonitorTileOrFrame(w, monitor_, mi.rcMonitor, mi.rcWork, tiles))
            return true;
    }
    return false;
}

void MenuBar::GuardStacking()
{
    if (!on_ || !shown_ || !surface_.Visible() || !monitor_)
        return;
    const HWND hwnd = surface_.Hwnd();
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd))
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    const CoverScan scan = ScanCoverAbove(false);
    const bool lostTopmost = (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0;
    if (!scan.protectedAbove && (scan.cover || lostTopmost)) {
        if (!scan.cover || AllowRaise(raises_, scan.cover))
            surface_.RaiseTopmost();
    }
}

void MenuBar::TickNetwork()
{
    if (sampleNetwork)
        sampleNetwork(net_);
    else
        net_.Sample();
    const MenuBarNetSpeed next{net_.UpBps(), net_.DownBps(), net_.Linked()};
    if (next != netSpeed_) {
        netSpeed_ = next;
        if (onNetSpeedChanged)
            onNetSpeedChanged(netSpeed_);
        surface_.Invalidate();
    }
    if (onNetSampled)
        onNetSampled();
}

void MenuBar::ReleaseAppBar()
{
    on_ = false;
    shown_ = false;
    if (HWND hwnd = surface_.Hwnd()) {
        KillTimer(hwnd, kStackTimer);
        KillTimer(hwnd, kFinishHideTimer);
    }
    slide_.ResetHidden();
    if (appBar_.Active())
        appBar_.Release(surface_.Hwnd(), kRemoveRetryTimer, kRemoveRetryMs, true);
}

// The strip at the top of the screen is the bar's: maximized windows end below it. Only the
// always-visible mode keeps it — "fullscreen" and "always" leave the whole screen to the windows.
void MenuBar::UpdateAppBar(bool on, bool reRegister)
{
    const HWND hwnd = surface_.Hwnd();
    if (!hwnd)
        return;
    on = on && visibility_.autoHide == L"never";
    if (!on) {
        appBar_.Release(hwnd, kRemoveRetryTimer, kRemoveRetryMs);
        return;
    }
    if (!on_)
        return;
    const AppBarReserveResult res =
        appBar_.Reserve(hwnd, AppBarNotice(), kRemoveRetryTimer, monitor_, BarEdge::Top, rect_, int(rect_.bottom - rect_.top), reRegister);
    if (res.ok && !res.exact) {
        const RECT granted = appBar_.Rect();
        Log(L"menubar: app bar granted (%ld,%ld,%ld,%ld), wanted (%ld,%ld,%ld,%ld)", granted.left, granted.top, granted.right, granted.bottom, rect_.left,
            rect_.top, rect_.right, rect_.bottom);
    }
}

void MenuBar::ScheduleClockTimer()
{
    if (!on_ || !surface_.Hwnd())
        return;
    SYSTEMTIME st{};
    GetLocalTime(&st);
    const UINT elapsedMs = UINT(st.wSecond) * 1000U + UINT(st.wMilliseconds);
    const UINT delayMs = std::clamp<UINT>(elapsedMs < 60000U ? (60000U - elapsedMs + 50U) : 60050U, 250U, 60100U);
    SetTimer(surface_.Hwnd(), kClockTimer, delayMs, nullptr);
}

bool MenuBar::HandleAppBarNotice(WPARAM w, LPARAM l)
{
    if (w == ABN_POSCHANGED) {
        if (!on_) {
            // Explorer sending ABN_POSCHANGED means it still holds surface_.Hwnd().
            appBar_.ArmRemove();
            UpdateAppBar(false);
        } else {
            appBar_.InvalidatePos();
            Place();
            GuardStacking();
        }
    } else if (w == ABN_FULLSCREENAPP) {
        if (l != 0 && monitor_) {
            HWND fg = GetForegroundWindow();
            HWND root = fg ? GetAncestor(fg, GA_ROOT) : nullptr;
            shellFullscreenHwnd_ = IsShellFullscreenCandidate(root, monitor_) ? root : nullptr;
        } else {
            shellFullscreenHwnd_ = nullptr;
        }
        UpdateShown();
    }
    return true;
}

bool MenuBar::HandleStateMessage(UINT m, WPARAM w, LPARAM l)
{
    if (m == kMsgWeather) {
        WeatherChanged();
        return true;
    }
    if (m == kMsgIcons) {
        auto icons = TakePosted<std::vector<IconImage>>(l);
        if (icons && w == iconGen_ && icons->size() == apps_.size()) {
            appIcons_ = std::move(*icons);
            if (on_) {
                Layout();
                surface_.Invalidate();
            }
        }
        return true;
    }
    if (m == kMsgRadio && (btPresent_ != (w != 0) || btOn_ != (l != 0))) {
        btPresent_ = w != 0, btOn_ = l != 0;
        if (onRadioChanged)
            onRadioChanged(btPresent_, btOn_);
        if (on_) {
            Layout();
            surface_.Invalidate();
        }
    }
    if (m == kMsgSysMon) {
        const MenuBarSysMon next{int(w & 0xFF), int(l), int((w >> 8) & 0xFF)};
        if (onSysMonSampled)
            onSysMonSampled(next);
        if (next != sysMon_) {
            const bool gpuVisChanged = (next.gpu >= 0) != (sysMon_.gpu >= 0);
            sysMon_ = next;
            if (onSysMonChanged)
                onSysMonChanged(sysMon_);
            if (on_) {
                if (gpuVisChanged)
                    Layout();
                surface_.Invalidate();
            }
        }
        return true;
    }
    if (m == kMsgQuota) {
        const auto next = TakePosted<QuotaReading>(l);
        if (next && *next != quota_) {
            quota_ = *next;
            if (onQuotaChanged)
                onQuotaChanged(quota_);
            if (on_)
                surface_.Invalidate();
        }
        return true;
    }
    return m == kMsgRadio;
}

bool MenuBar::Message(UINT m, WPARAM w, LPARAM l, LRESULT& result)
{
    if (m == AppBarNotice() && AppBarNotice())
        return HandleAppBarNotice(w, l);
    if (m == WM_WINDOWPOSCHANGING && (!on_ || !shown_)) {
        if (auto* wp = reinterpret_cast<WINDOWPOS*>(l))
            wp->flags &= ~SWP_SHOWWINDOW;
        return false;
    }
    if (m == WM_SYSCOMMAND && (w & 0xFFF0) == SC_MINIMIZE) {
        result = 0;
        return true;
    }
    // Windows' light or dark mode changed: the system style turns with it.
    if (m == WM_SETTINGCHANGE && style_ == MenuBarStyle::System && l && wcscmp(reinterpret_cast<const wchar_t*>(l), L"ImmersiveColorSet") == 0) {
        if (const bool light = SystemUsesLight(); light != systemLight_) {
            systemLight_ = light;
            if (on_)
                ApplyBackdrop(), surface_.Invalidate();
        }
        return false;
    }
    if (m == WM_TIMECHANGE) {
        if (on_) {
            clock_ = Clock();
            ScheduleClockTimer();
            Layout();
            surface_.Invalidate();
        }
        return false;
    }
    if (m == kMsgWeather || m == kMsgIcons || m == kMsgRadio || m == kMsgSysMon || m == kMsgQuota)
        return HandleStateMessage(m, w, l);
    switch (m) {
    case WM_TIMER: return TimerMessage(w);
    case WM_DISPLAYCHANGE:
    case WM_DPICHANGED:
        RefreshDisplays(); // off, it holds no room: a display change at logon must not reserve one
        result = 0;
        return true;
    case WM_CAPTURECHANGED:
        if (reinterpret_cast<HWND>(l) != surface_.Hwnd() && (pressed_ >= 0 || appDragArmed_ || appDragging_)) {
            if (appDragging_)
                CancelAppDragging();
            else {
                pressed_ = -1;
                appDragArmed_ = false;
                surface_.Invalidate();
            }
        }
        return true;
    case WM_MOUSEMOVE:
    case WM_MOUSELEAVE:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP: return MouseMessage(m, w, POINT{GET_X_LPARAM(l), GET_Y_LPARAM(l)});
    default: return false;
    }
}

bool MenuBar::TimerMessage(WPARAM w)
{
    if (w == kClockTimer) {
        if (!on_)
            return true;
        if (std::wstring now = Clock(); now != clock_) {
            clock_ = std::move(now);
            Layout();
            surface_.Invalidate();
        }
        ScheduleClockTimer();
        return true;
    }
    if (w == kStackTimer) {
        if (!on_)
            return true;
        if (monitor_ && appBar_.NeedsRefresh())
            UpdateAppBar(true, true);
        UpdateShown();
        GuardStacking();
        if (SamplesNetwork())
            TickNetwork();
        return true;
    }
    if (w == kPointerTimer) {
        if (on_)
            WatchPointer();
        return true;
    }
    if (w == kTipTimer) {
        KillTimer(surface_.Hwnd(), kTipTimer);
        ShowHoverTip();
        return true;
    }
    if (w == kRemoveRetryTimer) {
        if (!on_ && appBar_.Active())
            UpdateAppBar(false);
        else
            KillTimer(surface_.Hwnd(), kRemoveRetryTimer);
        return true;
    }
    if (w == kFinishHideTimer) {
        FinishHide();
        return true;
    }
    return false;
}

void MenuBar::ResetAppDropPreview()
{
    dropPreview_ = false;
    dropSourceSlot_.reset();
    dropSourceApp_.reset();
    dropCenters_.clear();
    dropApps_.clear();
    dropInsert_ = 0;
}

void MenuBar::BeginAppDropPreview(std::optional<size_t> sourceSlot)
{
    dropDirty_ = false;
    dropSourceSlot_ = sourceSlot;
    if (sourceSlot && *sourceSlot < appSlots_.size())
        dropSourceApp_ = appSlots_[*sourceSlot].appIndex;
    dropCenters_.clear();
    dropApps_.clear();
    for (size_t slot = 0; slot < appSlots_.size(); ++slot) {
        if (sourceSlot && slot == *sourceSlot)
            continue;
        const std::wstring key = L"#app:" + std::to_wstring(slot);
        const auto item = std::ranges::find_if(items_, [&](const Item& it) { return it.key == key; });
        if (item == items_.end())
            continue;
        dropCenters_.push_back((item->left + item->right) * 0.5f);
        dropApps_.push_back(appSlots_[slot].appIndex);
    }
    dropInsert_ = sourceSlot ? std::min(*sourceSlot, dropCenters_.size()) : 0;
    dropPreview_ = true;
}

std::optional<MenuBarDropTarget> MenuBar::TrackAppDropAt(POINT screen, bool external)
{
    RECT bounds = rect_;
    const bool inside = on_ && shown_ && PtInRect(&bounds, screen);
    if (!inside) {
        if (external && dropPreview_ && !appDragging_)
            CancelAppDrop();
        return std::nullopt;
    }
    if (external && appDragging_)
        return std::nullopt;
    const bool began = !dropPreview_;
    if (began)
        BeginAppDropPreview(external ? std::nullopt : std::optional<size_t>(draggedSlot_));
    const float x = (screen.x - rect_.left) / scale_;
    const size_t insert = MenuBarInsertSlot(dropCenters_, x);
    if (began || insert != dropInsert_) {
        dropInsert_ = insert;
        Layout();
        surface_.Invalidate();
    }
    const auto hole = std::ranges::find_if(items_, [](const Item& it) { return it.key == L"#app-hole"; });
    if (hole == items_.end())
        return std::nullopt;
    return MenuBarDropTarget{
        MenuBarAppDropIndex(dropApps_, dropInsert_, apps_.size(), dropSourceApp_),
        POINT{rect_.left + LONG(std::lround((hole->left + hole->right) * 0.5f * scale_)), rect_.top + LONG(std::lround(kHeight * 0.5f * scale_))}};
}

std::optional<MenuBarDropTarget> MenuBar::TrackAppDrop(POINT screen) { return TrackAppDropAt(screen, true); }

std::optional<MenuBarDropTarget> MenuBar::TakeAppDrop(POINT screen)
{
    auto target = TrackAppDropAt(screen, !appDragging_);
    if (target) {
        dropDirty_ = true;
        ResetAppDropPreview();
    }
    return target;
}

void MenuBar::CancelAppDrop()
{
    const bool redraw = dropPreview_ || dropDirty_;
    ResetAppDropPreview();
    dropDirty_ = false;
    if (on_ && redraw) {
        dropDirty_ = true;
        Layout();
        dropDirty_ = false;
        surface_.Invalidate();
    }
}

void MenuBar::CancelAppDragging()
{
    appDragArmed_ = appDragging_ = false;
    pressed_ = -1;
    SharedMenuBarDragOverlay().Cancel();
    CancelAppDrop();
    if (surface_.Hwnd() && GetCapture() == surface_.Hwnd())
        ReleaseCapture();
    surface_.Invalidate();
}

bool MenuBar::StartKeptAppDrag(POINT screen)
{
    if (pressed_ < 0 || size_t(pressed_) >= items_.size() || !items_[size_t(pressed_)].key.starts_with(L"#app:"))
        return false;
    draggedSlot_ = std::stoul(items_[size_t(pressed_)].key.substr(5));
    if (draggedSlot_ >= appSlots_.size())
        return false;
    TrayIcon shown;
    if (const auto tray = TrayForSlot(draggedSlot_))
        shown = *tray;
    else
        shown.image = DragImageForSlot(draggedSlot_);
    draggedApp_ = appSlots_[draggedSlot_].appIndex;
    appDragging_ = true;
    appDragArmed_ = false;
    pressed_ = hover_ = -1;
    HideHoverTip();
    SharedMenuBarDragOverlay().Show(shown, screen);
    TrackAppDropAt(screen, false);
    return true;
}

bool MenuBar::OnMenuMouseMove(WPARAM w, POINT pt)
{
    if ((appDragArmed_ || appDragging_) && (w & MK_LBUTTON) == 0) {
        CancelAppDragging();
        return true;
    }
    const POINT screen = surface_.ContentToScreen(pt);
    if (appDragArmed_ && !appDragging_ &&
        (std::abs(pt.x - appDragStart_.x) > GetSystemMetrics(SM_CXDRAG) || std::abs(pt.y - appDragStart_.y) > GetSystemMetrics(SM_CYDRAG)))
        if (StartKeptAppDrag(screen))
            return true;
    if (appDragging_) {
        SharedMenuBarDragOverlay().Move(screen);
        TrackAppDropAt(screen, false);
        return true;
    }
    if (!tracking_) {
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, surface_.Hwnd(), 0};
        tracking_ = TrackMouseEvent(&tme) != FALSE;
    }
    if (const int i = ItemAt(pt); i != hover_) {
        hover_ = i;
        surface_.Invalidate();
        ArmHoverTip();
        if (onTrayHover) {
            if (i >= 0 && items_[size_t(i)].key.starts_with(L"#app:")) {
                const size_t slot = std::stoul(items_[size_t(i)].key.substr(5));
                if (const auto tray = TrayForSlot(slot))
                    onTrayHover(tray.get(), EntryRect(items_[size_t(i)].key));
                else
                    onTrayHover(nullptr, {});
            } else {
                onTrayHover(nullptr, {});
            }
        }
    }
    return true;
}

bool MenuBar::OnMenuMouseLeave()
{
    tracking_ = false;
    HideHoverTip();
    if (onTrayHover)
        onTrayHover(nullptr, {});
    if (appDragging_)
        return true;
    if (pressed_ >= 0 || hover_ >= 0)
        pressed_ = hover_ = -1, surface_.Invalidate();
    return true;
}

bool MenuBar::OnMenuLeftDown(POINT pt)
{
    HideHoverTip();
    const int i = ItemAt(pt);
    if (i >= 0) {
        pressed_ = i;
        appDragStart_ = pt;
        appDragArmed_ = items_[size_t(i)].key.starts_with(L"#app:");
        SetCapture(surface_.Hwnd());
        surface_.Invalidate();
    }
    return true;
}

bool MenuBar::OnMenuLeftUp(POINT pt)
{
    if (appDragging_) {
        auto target = TakeAppDrop(surface_.ContentToScreen(pt));
        const size_t from = draggedApp_;
        appDragging_ = appDragArmed_ = false;
        pressed_ = -1;
        if (GetCapture() == surface_.Hwnd())
            ReleaseCapture();
        if (!target) {
            SharedMenuBarDragOverlay().Cancel();
            CancelAppDrop();
            return true;
        }
        const bool saved = from == target->appIndex || (onAppReorder && onAppReorder(from, target->appIndex));
        if (saved) {
            SharedMenuBarDragOverlay().Drop(target->center);
            if (dropDirty_) {
                dropDirty_ = false;
                Layout();
            }
            surface_.Invalidate();
        } else {
            SharedMenuBarDragOverlay().Cancel();
            CancelAppDrop();
        }
        return true;
    }
    const int i = ItemAt(pt);
    const bool same = i >= 0 && i == pressed_;
    pressed_ = -1;
    appDragArmed_ = false;
    if (GetCapture() == surface_.Hwnd())
        ReleaseCapture();
    surface_.Invalidate();
    pressX_ = float(pt.x) / scale_;
    if (same)
        Press(i);
    return true;
}

bool MenuBar::OnMenuRightUp(POINT pt)
{
    const int i = ItemAt(pt);
    if (i >= 0 && items_[size_t(i)].key.starts_with(L"#app:"))
        if (const auto tray = TrayForSlot(std::stoul(items_[size_t(i)].key.substr(5))); tray && onTrayClick)
            onTrayClick(*tray, EntryRect(items_[size_t(i)].key), true);
    return true;
}

bool MenuBar::MouseMessage(UINT m, WPARAM w, POINT pt)
{
    if (slide_.retracting)
        return false;
    switch (m) {
    case WM_MOUSEMOVE: return OnMenuMouseMove(w, pt);
    case WM_MOUSELEAVE: return OnMenuMouseLeave();
    case WM_LBUTTONDOWN: return OnMenuLeftDown(pt);
    case WM_LBUTTONUP: return OnMenuLeftUp(pt);
    case WM_RBUTTONDOWN: HideHoverTip(); return true;
    case WM_RBUTTONUP: return OnMenuRightUp(pt); // a kept app's tray icon: its own menu, as in the tray
    default: return false;
    }
}

} // namespace atrium
