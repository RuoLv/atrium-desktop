// Sidebar (DESIGN.md §17): a single glass sheet along one screen edge holding clipboard history,
// recently opened files and the Shelf. Reveals from the outer screen edge or by shortcut, with a
// search field over per-section scrolling, collapsible headers and draggable splitters; every
// item can be dragged out.
#pragma once

#include "icon_image.h"
#include "motion.h"
#include "shell/clipboard_history.h"
#include "shell/displays.h"
#include "shell/drop_target.h"
#include "shell/file_sizes.h"
#include "shell/recent_files.h"
#include "shell/shelf_store.h"
#include "ui/kit.h"
#include "ui/sidebar_model.h"
#include "ui/surface.h"
#include "ui/text_field.h"

#include <windows.h>

#include <array>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace atrium {

class Sidebar {
public:
    enum class RevealMode { Shortcut, Edge };

    struct Options {
        bool enabled = false;
        // The edge it comes out at on a display (left or not); none: not on that one.
        std::function<std::optional<bool>(HMONITOR)> onLeftAt = [](HMONITOR) { return std::optional(false); };
        bool remoteVisible = false;
        std::array<bool, sidebar::kSectionCount> sections{true, true, true};
        bool atriumClipboard = false; // recorded by Atrium instead of Windows' clipboard history
        size_t clipboardLimit = 200;
        bool clipboardPaused = false;
        size_t recentLimit = 100;
        float radius = 0.f;
    };

    explicit Sidebar(HINSTANCE instance);
    ~Sidebar();
    Sidebar(const Sidebar&) = delete;
    Sidebar& operator=(const Sidebar&) = delete;

    void Configure(const Options& options);
    void Open(RECT work, HWND previous, RevealMode mode);
    void Toggle(RECT work, HWND previous);
    void Close(bool animate = true);
    bool Visible() const { return surface_.Visible() && !retracting_; }

    // Called when edge hover triggers reveal so ExtrasHost can dismiss other popups first.
    std::function<void(RECT work)> onEdgeSummon;

private:
    friend struct SidebarTestAccess;
    void StopClipboard();
    static constexpr UINT_PTR kEdgePollTimer = 0x5401;
    static constexpr UINT_PTR kLeaveCheckTimer = 0x5402;
    static constexpr UINT_PTR kScrollFadeTimer = 0x5403;
    static constexpr UINT_PTR kPasteSendTimer = 0x5404;
    static constexpr UINT_PTR kFinishCloseTimer = 0x5405;
    static constexpr UINT_PTR kSearchCaretTimer = 0x5406;
    static constexpr UINT_PTR kConfirmTimer = 0x5407;
    static constexpr UINT kOutsideClickMsg = WM_APP + 0x61;
    static constexpr UINT kClipboardReadyMsg = WM_APP + 0x62;
    static constexpr UINT kClipboardPasteMsg = WM_APP + 0x63;
    static constexpr UINT kRecentReadyMsg = WM_APP + 0x64;
    static constexpr UINT kIconReadyMsg = WM_APP + 0x65;
    static constexpr UINT kRecentChangedMsg = WM_APP + 0x66;
    static constexpr UINT kRecentSizeMsg = WM_APP + 0x67;
    static constexpr UINT kShelfSizeMsg = WM_APP + 0x68;

    static constexpr double kOpenMs = 280.0;
    static constexpr double kCloseMs = 200.0;
    static constexpr UINT kConfirmMs = 4000;
    static constexpr float kSlideDip = 48.f;
    static constexpr ULONGLONG kEdgeSummonMs = 250;
    static constexpr ULONGLONG kEdgeDismissMs = 400;
    static constexpr float kScrollWheelStep = 96.f;
    static constexpr float kScrollTrackPad = 4.f;
    static constexpr float kScrollMinThumb = 28.f;

    // What a hover action does to its item (DESIGN §17: Remove, Add to Shelf, Reveal).
    enum class Action : uint8_t { None, Remove, Shelve, Reveal };

    // An item under the pointer: its section, its index in that section's view, and the action button if any.
    struct Hit {
        int sec = -1;
        int index = -1;
        Action action = Action::None;
        bool operator==(const Hit&) const = default;
        bool Item() const { return sec >= 0 && index >= 0; }
    };

    struct ClipCard {
        size_t itemIndex = 0;
        float y = 0, h = 0;
        float contentH = 0;
        float imgW = 0, imgH = 0;
        std::wstring text; // three lines at most, ending in "…" when cut
        std::wstring metaText;
        std::wstring fileTitle, fileFolder;
    };

    struct RecentRow {
        bool header = false;
        std::wstring title, subtitle, path;
        float y = 0, h = 0;
    };

    struct ShelfTile {
        size_t itemIndex = 0;
        std::wstring name;
    };

    struct RecentSnapshot {
        std::vector<recent::Entry> entries;
        bool enabled = true;
    };

    struct Size {
        uint64_t bytes = 0;
        bool approximate = false;
        bool known = false;
        uint64_t request = 0;
    };

    struct IconJob {
        std::wstring path;
        int px = 0;
    };
    struct IconRead {
        std::wstring path;
        int px = 0;
        IconImage image;
    };

    // Painting (sidebar_paint.cpp).
    void Paint(Canvas& c);
    void PaintSearch(Canvas& c, const Theme& t);
    void PaintSectionHeader(Canvas& c, const Theme& t, sidebar::Section sec);
    void PaintClipboardBody(Canvas& c, const Theme& t, const D2D1_RECT_F& body);
    void PaintClipboardCard(Canvas& c, const Theme& t, size_t idx, const ClipCard& card, float y);
    void PaintRecentBody(Canvas& c, const Theme& t, const D2D1_RECT_F& body);
    void PaintRecentRow(Canvas& c, const Theme& t, size_t idx, const RecentRow& row, float y);
    void PaintShelfBody(Canvas& c, const Theme& t, const D2D1_RECT_F& body);
    void PaintShelfTile(Canvas& c, const Theme& t, size_t idx, D2D1_RECT_F r);
    void PaintActions(Canvas& c, const Theme& t, const Hit& item, float right, float midY);
    bool PaintEmpty(Canvas& c, const Theme& t, sidebar::Section sec, const D2D1_RECT_F& body, const kit::EmptyContent& e);
    void PaintSplitters(Canvas& c, const Theme& t);
    void PaintScrollbar(Canvas& c, const Theme& t, size_t secIdx, const D2D1_RECT_F& body);
    void PaintFileIcon(Canvas& c, const Theme& t, const std::wstring& path, D2D1_RECT_F at, int px);
    void BeginSectionScrollFade(Canvas& c, const D2D1_RECT_F& body, size_t secIdx, bool& faded) const;

    // Input and hit testing (sidebar_input.cpp).
    bool Message(UINT m, WPARAM w, LPARAM l, LRESULT& result);
    bool MouseMessage(UINT m, WPARAM w, LPARAM l, LRESULT& result);
    bool OnTimer(WPARAM id);
    void OnMouseMove(POINT pt);
    void OnMouseDown(POINT pt);
    void OnMouseUp(bool released);
    void OnMouseWheel(POINT screenPt, short delta);
    bool OnSetCursor(LPARAM l);
    void OnOutsideMouseDown(POINT screen);
    void ClearHover();
    D2D1_POINT_2F ToDip(POINT pt) const;
    int HeaderActionAt(D2D1_POINT_2F p) const;
    int HeaderAt(D2D1_POINT_2F p) const;
    int SplitterAt(D2D1_POINT_2F p) const;
    int ScrollbarAt(D2D1_POINT_2F p) const;
    int SectionBodyAt(D2D1_POINT_2F p) const;
    int EmptyActionAt(D2D1_POINT_2F p) const;
    Hit ItemAt(D2D1_POINT_2F p) const;
    std::vector<Action> ActionsOf(const Hit& item) const;
    D2D1_RECT_F ItemRect(const Hit& item) const;
    void ActionAnchor(const Hit& item, float& right, float& midY) const;
    D2D1_RECT_F SearchRect() const;
    void FocusSearch();

    // Items: views, actions, dragging and the Shelf (sidebar_items.cpp).
    void RebuildClipboardMetrics();
    void RebuildRecentRows();
    void RebuildShelfTiles();
    void RebuildAll();
    void OnClipboardSnapshot(std::unique_ptr<clipboard::Snapshot> snap);
    void OnRecentSnapshot(std::unique_ptr<RecentSnapshot> snap);
    void OnSize(sidebar::Section sec, std::unique_ptr<file_sizes::SizeResult> result);
    std::vector<std::wstring> PathsOf(const Hit& item) const;
    void Click(const Hit& item);
    void RunAction(const Hit& item);
    void Shelve(const Hit& item);
    void ShelfChanged(); // its tiles, layout and size again
    void RemoveShelfItem(size_t itemIndex);
    void ClearSection(sidebar::Section sec);
    void OnHeaderAction(sidebar::Section sec);
    void CancelConfirm();
    void StartDrag();
    bool InShelf(POINT screen) const;
    bool OnDropOver(POINT screen);
    bool OnDrop(POINT screen, const std::vector<std::wstring>& paths);
    std::wstring HeaderSummary(sidebar::Section sec) const;
    bool SectionEmpty(sidebar::Section sec) const;

    // State, layout and workers (sidebar.cpp).
    void UpdateLayout();
    void PublishGlass(float slideX, float alpha, bool animating);
    void FinishClose();
    void PollEdgeSummon();
    void PollEdgeLeave();
    void SendPasteKeystroke();
    float ContentHeight(size_t secIdx) const;
    float MaxScroll(size_t secIdx) const;
    bool ScrollbarThumbRect(size_t secIdx, float& trackTop, float& trackBottom, float& thumbTop, float& thumbH) const;
    void NoteScrollActivity(size_t secIdx, double durationMs = 950.0);
    void DragScrollTo(size_t secIdx, float dipY);
    bool Holding() const; // a drag, a press or a confirmation keeps the sidebar out
    void ShellWorker(HWND ui);
    void RequestRecentRefresh();
    void QueueShellJob(std::function<void()> job);
    void WantIcon(const std::wstring& path, int px);
    void OnIconsReady();
    void Launch(const std::wstring& path);
    bool SectionOn(sidebar::Section sec) const { return config_.enabled[static_cast<size_t>(sec)]; }

    Surface surface_;
    Options options_;
    bool onLeft_ = false;
    float radius_ = sidebar::kRadius;
    sidebar::SectionConfig config_;
    sidebar::Layout layout_;
    kit::TextField search_;

    float w_ = sidebar::kWidth, h_ = 640.f, winW_ = sidebar::kWidth + sidebar::kEdgeMargin, panelLeft_ = 0.f;
    RevealMode mode_ = RevealMode::Shortcut;
    HWND previous_ = nullptr;
    HWND pasteTarget_ = nullptr;
    bool retracting_ = false;
    float animStart_ = 0.f, animValue_ = 0.f;
    double animStartMs_ = 0.0, lastPaint_ = 0.0;
    int mouseWatcherToken_ = 0;

    // Edge summon / dismiss state.
    EdgeDwellState edgeDwell_;
    HMONITOR edgeMonitor_ = nullptr;
    bool edgeCooldown_ = false;
    ULONGLONG leaveSinceMs_ = 0;

    // Data and the views built from it (filtered by the search).
    std::unique_ptr<clipboard::Source> clipboard_;
    clipboard::Snapshot clipSnap_;
    std::vector<ClipCard> clipCards_;
    float clipContentH_ = 0.f;
    std::vector<std::wstring> pendingThumbnails_;
    RecentSnapshot recent_;
    std::vector<RecentRow> recentRows_;
    float recentContentH_ = 0.f;
    std::unique_ptr<recent::Watcher> recentWatcher_;
    shelf::Store shelf_;
    std::vector<ShelfTile> shelfTiles_;
    std::unique_ptr<drop_target::DropTarget> dropTarget_;
    bool dropHover_ = false;
    std::unique_ptr<file_sizes::SizeCalculator> recentSizer_, shelfSizer_;
    Size recentSize_, shelfSize_;
    std::wstring query_;

    std::array<std::optional<D2D1_RECT_F>, sidebar::kSectionCount> emptyActionRects_{};
    std::array<D2D1_RECT_F, sidebar::kSectionCount> headerActionRects_{};
    int confirmSec_ = -1;
    ULONGLONG confirmAtMs_ = 0;

    // Per-section scroll state.
    std::array<float, sidebar::kSectionCount> scroll_{};
    std::array<float, sidebar::kSectionCount> scrollTarget_{};
    std::array<double, sidebar::kSectionCount> scrollActiveUntil_{};
    std::array<bool, sidebar::kSectionCount> scrollHover_{};
    std::array<motion::Follow, sidebar::kSectionCount> scrollBarVis_{};
    int scrollDraggingSec_ = -1;
    float scrollDragOffset_ = 0.f;

    // Splitter drag state.
    int splitterHover_ = -1;
    int splitterDragging_ = -1;
    float splitterDragStartY_ = 0.f;
    sidebar::Layout splitterDragBaseLayout_;
    sidebar::SectionConfig splitterDragBaseCfg_;

    // Hover, press and drag state.
    bool tracking_ = false;
    int headerHover_ = -1;
    int headerActionHover_ = -1;
    int emptyActionHover_ = -1;
    Hit hover_;
    Hit press_;
    POINT pressPt_{};
    bool dragging_ = false;
    kit::States states_;

    // Shell worker (recent files, file icons and shell verbs).
    int iconPx_ = 32, shelfIconPx_ = 56;
    std::map<std::wstring, IconImage> fileIcons_; // by path|px; empty while loading
    std::mutex workerMu_;
    std::condition_variable workerCv_;
    bool workerStop_ = false;
    bool recentRequested_ = false;
    size_t recentLimit_ = 100;
    std::deque<IconJob> iconJobs_;
    std::deque<IconRead> iconResults_;
    std::deque<std::function<void()>> shellJobs_;
    std::thread workerThread_;
};

} // namespace atrium
