// Desktop widgets after macOS's (Sonoma and later): pieces of the bar's glass
// on the desktop, in a grid on the selected desktop display whose halves hug its edges. They
// stand just above the desktop, below normal windows; during Show Desktop they
// sit at the bottom of the topmost band (above the raised desktop, below bars,
// menus, and popups), always clear glass with its ink and a few of macOS's
// colours (widget_faces). Drag one to move it (it snaps to the
// grid), or by its bottom corner to resize it; right-click for its sizes, to
// remove it or to add another. Notes and reminders take typing (the input
// method too) after a click. The layout and the widgets' content are saved in
// %LOCALAPPDATA%\Atrium\widgets.json.
#pragma once

#include "bar_edge.h"
#include "shell/app_catalog.h"
#include "shell/displays.h"
#include "ui/glass_menu.h"
#include "render/music_bars.h"
#include "ui/widget_faces.h"

#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace atrium {

class MediaSessionWatcher;
struct WidgetStackPlan;

struct WidgetDisplay {
    std::wstring id;
    HMONITOR monitor = nullptr;
    RECT bounds{};
    RECT work{};
    bool primary = false;
    // Stage Manager's strip on this display (-1 left, +1 right, 0 none): the grid leaves it room (#255).
    int stageSide = 0;
    std::optional<BarEdge> barEdge = BarEdge::Bottom;
    float scale = 0.f; // <= 0: resolved via PopupScale(work)
    bool menuBar = false; // top menu bar enabled on this display: keep 24 DIP top strip across all visibility modes
    bool widgets = true;  // widgets show on this display
    bool onRight = false; // the grid hugs the right edge

    WidgetDisplay WithGeometry(const DisplayInfo& d) const
    {
        WidgetDisplay next = *this;
        next.monitor = d.monitor;
        next.bounds = d.bounds;
        next.work = d.work;
        next.primary = d.primary;
        next.scale = 0.f;
        return next;
    }
};

struct WidgetRecord {
    WidgetKind kind = WidgetKind::Clock;
    WidgetSize size = WidgetSize::Small;
    int col = 0, row = 0;
    std::wstring display;
    WidgetContent content;
};

struct WidgetLayoutData {
    std::vector<WidgetRecord> widgets;
    std::vector<std::wstring> seededDisplays;
};

struct WidgetPlacement {
    std::wstring display;
    WidgetSize size = WidgetSize::Small;
    int col = 0, row = 0;
};

struct WidgetDropTarget {
    std::wstring display;
    int col = 0, row = 0;
    bool changed = false;
};

RECT WidgetDisplayWorkArea(const WidgetDisplay& display);
float WidgetDisplayScale(const WidgetDisplay& display);
int WidgetDisplayCols(const WidgetDisplay& display);
int WidgetDisplayRows(const WidgetDisplay& display);
RECT WidgetDisplayCellRect(const WidgetDisplay& display, int col, int row, WidgetSize size);
WidgetContent CopyWidgetContent(const WidgetContent& src);
bool ParseWidgetLayoutJson(const std::wstring& text, const std::wstring& desktopDisplayId, WidgetLayoutData& out);
std::wstring SerializeWidgetLayoutJson(const WidgetLayoutData& data);
bool RebindWidgetDisplays(std::vector<WidgetRecord>& widgets, const std::vector<WidgetDisplay>& displays, std::vector<BYTE> (*identity)(const std::wstring&));
bool SeedMissingWidgetDisplays(std::vector<WidgetRecord>& widgets, std::vector<std::wstring>& seededDisplays, const std::vector<WidgetDisplay>& displays,
                               const std::wstring& desktopDisplayId, bool allDisplays);
WidgetDropTarget ResolveWidgetDropTarget(const std::vector<WidgetDisplay>& activeDisplays, const std::wstring& sourceDisplay, int sourceCol, int sourceRow,
                                         WidgetSize size, RECT droppedRect, POINT releasePoint, const std::vector<WidgetPlacement>& occupied);

class DesktopWidgets {
public:
    explicit DesktopWidgets(HINSTANCE instance);
    ~DesktopWidgets();
    DesktopWidgets(const DesktopWidgets&) = delete;
    DesktopWidgets& operator=(const DesktopWidgets&) = delete;

    void SetEnabled(bool on);
    void SetStatus(const SystemStatus& status);
    // Connected displays with per-display stage side and bar edge, the resolved desktop display ID,
    // and whether widgets appear on every connected display ("all") or only the desktop display ("desktop").
    void SetDisplays(std::vector<WidgetDisplay> displays, std::wstring desktopDisplayId, bool allDisplays, bool refresh = false);
    void SetMaterial(WidgetMaterial material);
    void SetLocation(const WidgetLocationConfig& location);
    // A language change: the weather's labels are fetched, so fetch them again and repaint.
    void ReloadLanguage();
    // Adds a widget in the first free place on `displayId` (or the desktop display); false when there is no room.
    // `options`: its own settings as JSON (docs/SETTINGS-PROTOCOL.md, "Widget options"; empty: the defaults).
    bool Add(WidgetKind kind, WidgetSize size, const std::wstring& displayId = {}, const std::wstring& options = {});
    // A widget's own settings, from the settings app: `options` names it by "id"; false when it is gone.
    bool SetOptions(const std::wstring& options);
    void OnShellRestart();
    void ReconnectMedia();
    void SampleNetworkWith(NetworkMonitor& bar);
    void SetMenuGpu(bool active);
    void SetGpuPercent(int percent) { world_.gpu = float(percent) / 100.f; }
    static bool ParseNames(const std::wstring& kind, const std::wstring& size, WidgetKind& outKind, WidgetSize& outSize);

    std::function<void()> onCalendar;    // a calendar widget was clicked
    std::function<void(const std::wstring& id, bool addFrom)> onWidgetSettings; // gallery on this display, or edit this widget
    // The apps' box's “+”: Launchpad picking apps (those `chosen` ticked), done with the ones ticked.
    std::function<void(const std::vector<std::wstring>& chosen, std::function<void(const std::vector<CatalogApp>&)> done)> onPickApps;
    std::function<void()> onStatusRequest;
    std::function<bool()> menuSamplesNetwork;
    GlassMenu* menu = nullptr;           // a widget's menu (main's)

private:
    struct Widget;
    static void CALLBACK OnWinEvent(HWINEVENTHOOK, DWORD, HWND, LONG, LONG, DWORD, DWORD);
    static LRESULT CALLBACK HostProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK EditHostProc(HWND, UINT, WPARAM, LPARAM);
    bool EnsureEditHost();
    void DestroyEditHost();
    void SyncEditHostRect(const Widget& w) const;
    void EndAnyEdit(const Widget* except = nullptr);
    bool ShouldStayVisible(const Widget& w) const;
    void OnHostTimer(WPARAM timerId);
    void BlinkCaret();
    void OnPhotoReady(LPARAM lp);
    void InvalidateKind(WidgetKind kind);
    // `w`: the widget asked for (its own place, where it has one); none: the shared place.
    SYSTEMTIME ResolveWidgetClockTime(const Widget* w = nullptr) const;
    std::wstring ResolveWidgetCity(const Widget* w = nullptr) const;
    void SyncOwnWeather(Widget& w); // the forecast of a widget with its own place
    void StopGpu();
    void Build();
    void BuildWidget(Widget& w);
    void Clear();
    void EnsureDisplays();
    void Load();
    bool SeedActiveDisplays();
    bool AddLoadedWidget(WidgetKind kind, WidgetSize size, int col, int row, const std::wstring& display, const WidgetContent& content);
    bool LoadFromJson(const std::wstring& text);
    void LoadDefaults();
    void Save() const;
    void SaveSoon(); // while typing
    Widget& Create(WidgetKind kind, WidgetSize size, int col, int row, const std::wstring& display);
    bool Has(const Widget* w) const;
    void Remove(Widget& w);
    void RemoveNow(Widget& w);
    void Resize(Widget& w, WidgetSize size);
    const WidgetDisplay* FindDisplay(const std::wstring& id) const;
    const WidgetDisplay* FindActiveDisplay(const std::wstring& id) const;
    bool IsDisplayActive(const std::wstring& id) const;
    float ScaleFor(const std::wstring& id) const;
    float MaxActiveScale() const;
    bool Fits(const WidgetDisplay& display, int col, int row, WidgetSize size, const Widget* except) const;
    bool FreeCellNear(const WidgetDisplay& display, float col, float row, WidgetSize size, const Widget* except, int& outCol, int& outRow) const;
    void Place(Widget& w, bool glide);
    void RefitToGrid(bool glide);
    void Glide();
    void PinSentinelBottom();
    void ParkTopmostFloor();
    void ScheduleRestackFollowup();
    void Restack();
    void OnDisplayChanged();
    void LogRestackAnomaly(const WidgetStackPlan& plan, HWND fg, DWORD swpErr, bool transition, bool restoredVisibility);
    void Tick();
    bool IsOurs(HWND h) const;
    // Bottom corner grips: -1 on the left, 1 on the right, 0 outside either grip.
    int GripAt(const Widget& w, POINT screen) const;
    void DragSize(Widget& w, POINT screen);
    LRESULT MouseActivate(const Widget& w, LPARAM lp) const;
    bool UpdateCursor(const Widget& w, LPARAM lp, LRESULT& r) const;
    bool Message(Widget& w, UINT m, WPARAM wp, LPARAM lp, LRESULT& r);
    bool OnWindowPosChanging(Widget& w, WINDOWPOS* pos);
    void RequestRestack();
    bool NeedsVisibilityRestore(const Widget& w) const;
    bool OnMouseWheel(Widget& w, WPARAM wp) const;
    bool OnMouseLeave(Widget& w) const;
    bool OnLButtonDown(Widget& w);
    bool OnMouseMove(Widget& w);
    bool OnLButtonUpOrCapture(Widget& w, UINT m, LPARAM lp);
    void FinishResize(Widget& w);
    void FinishDrag(Widget& w);
    void FinishShelfDrag(Widget& w);
    void UpdateShelfTarget(Widget& w, double now);
    void ShelfDragTick();
    void AttachDropTarget(Widget& w);
    void DetachDropTarget(Widget& w);
    void OnShelfDropHover(Widget* w, bool hovering);
    void OnShelfDropFiles(Widget* w, const std::vector<std::wstring>& paths);
    void Menu(Widget& w);
    void Activate(Widget& w);
    void Paint(Widget& w, Canvas& c);
    void StepBars(Widget& w, Canvas& c); // a music widget's bars, a frame on
    static float GlideScroll(Widget& w, Canvas& c);
    static void PaintShadow(Widget& w, Canvas& c, D2D1_RECT_F face);
    // Notes and reminders: a click starts typing, keys edit, losing the focus ends it.
    void Click(Widget& w, POINT content);
    void StartEdit(Widget& w, int item);
    void EndEdit(Widget& w, bool restoreForeground = true);
    bool Key(Widget& w, UINT m, WPARAM wp);
    bool HandleKeyDown(Widget& w, std::wstring& text, WPARAM wp, bool& changed);
    bool HandleKeyChar(Widget& w, std::wstring& text, wchar_t ch, bool& changed);
    bool HandleEnter(Widget& w, std::wstring& text, bool& changed);
    bool PasteClipboard(Widget& w);
    // Notes: the pointer's place turned into the caret at the next paint; the selection, and its copy.
    void PlaceCaret(Widget& w, bool extend);
    bool EraseSelection(Widget& w);
    bool CopySelection(Widget& w) const;
    void Insert(Widget& w, const std::wstring& s);
    void PlaceImeWindow(Widget& w);
    // Photos: a picture from the folder, read and scaled on a worker thread.
    void PickFolder(Widget& w);
    void AddToShelf(Widget& w);  // the organizer's “+”: apps from Launchpad, files from a file dialog
    void PickShelfFiles(Widget& w);
    void ShelfMenu(Widget& w, std::vector<MenuEntry>& entries, std::wstring& unpin) const;
    void KindMenu(Widget& w, std::vector<MenuEntry>& entries, std::wstring& unpin) const;
    bool ShelfCommand(Widget& w, int cmd, const std::wstring& unpin);
    void PickCity(Widget& w, POINT at);
    void LoadPhoto(Widget& w, bool another);
    void PhotoWorker();
    void SampleSystem();
    void OnMedia(LPARAM lp);       // a new snapshot of the session (WM_WIDGET_MEDIA)
    void UpdateSources();          // membership, display layout, clock location or shelf pins changed
    bool ActivateHit(Widget& w);   // a music widget's control, an organizer's item or filter: true when one was hit

    friend struct DesktopWidgetsTestAccess;
    struct PhotoJob {
        std::wstring current;
        bool another = false;
        std::wstring folder;
        void* widget = nullptr;
        unsigned gen = 0;
        UINT pw = 0, ph = 0;
        HWND host = nullptr;
    };

    HINSTANCE instance_;
    HWND host_ = nullptr; // timers, the menu's owner
    HWND editHost_ = nullptr; // card-sized click-through focus/IME proxy while editing
    HWND prevForeground_ = nullptr;
    Widget* editingWidget_ = nullptr;
    HWND zSentinel_ = nullptr; // dedicated invisible 0x0 bottom sentinel
    HWND topmostFloor_ = nullptr; // dedicated invisible 0x0 topmost-band anchor
    HWINEVENTHOOK hook_ = nullptr, minHook_ = nullptr, showHook_ = nullptr, uncloakHook_ = nullptr;
    bool enabled_ = false;
    bool allDisplays_ = false;
    std::wstring desktopDisplayId_;
    std::vector<WidgetDisplay> displays_;
    std::vector<std::wstring> seededDisplays_;
    bool oleReady_ = false;
    std::vector<std::unique_ptr<Widget>> widgets_;
    WidgetWorld world_;
    WidgetLocationConfig location_;
    WidgetMaterial material_ = WidgetMaterial::Glass;
    std::unique_ptr<WeatherSource> weather_;
    Weather sharedWeather_; // its latest: the shared place's
    std::unique_ptr<BluetoothBatteries> bluetooth_;
    std::unique_ptr<NetworkMonitor> network_;
    std::unique_ptr<MediaSessionWatcher> media_; // while a music widget shows
    std::shared_ptr<MusicFeed> beat_;              // its player's level, for the bars
    MediaSnapshot mediaSnap_;
    uint64_t mediaArtVersion_ = 0;
    std::unique_ptr<DesktopShelf> shelf_;        // the desktop's items, while an organizer shows
    std::vector<ShelfItem> shelfItems_;
    ChineseCalendar lunar_;
    int lastMinute_ = -1;
    uint64_t cpuIdle_ = 0, cpuTotal_ = 0; // the last GetSystemTimes
    bool diskSampled_ = false;
    ULONGLONG lastDiskSampleMs_ = 0;
    std::unordered_map<std::wstring, std::pair<float, double>> disks_; // by drive ("" is Windows'): in use 0..1, GB free
    bool menuGpu_ = false;
    HANDLE gpuQuit_ = nullptr; // the graphics load, read off the UI thread while a system widget shows it
    std::thread gpuThread_;
    unsigned photoGen_ = 0;
    std::mutex photoMu_;
    std::condition_variable photoCv_;
    std::deque<PhotoJob> photoJobs_;
    bool photoStop_ = false;
    std::thread photoWorker_;
    bool restackPosted_ = false;
    bool safetyDirty_ = false;
    bool wasShowDesktop_ = false;
    int restackFollowupStage_ = 0;
    ULONGLONG lastRestackLog_ = 0;
    std::wstring lastRestackSig_;
    // Only Restack may change a widget's place in the z-order: anything else
    // (showing the window, a click, the system) is held back in WM_WINDOWPOSCHANGING.
    bool zMoving_ = false;
};

} // namespace atrium
