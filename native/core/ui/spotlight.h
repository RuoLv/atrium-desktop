// Spotlight, as on macOS: a field of the bar's glass a fifth of the way down the display under the pointer
// (Alt+Space, or the menu bar's magnifier). Typing finds the apps, Windows' settings and tools (the start
// menu's catalog) at once and the files and folders whose names match (shell/file_search.h: every local
// drive with the enhanced search service, else the user's own folders); the glass grows down to the
// results, in sections (the top hit, apps, settings, folders, files) with a last row that carries the
// search on in File Explorer. Arithmetic and unit conversions are answered above them (shell/
// quick_answer.h), Enter copying the answer. The buttons at the field's end (Ctrl+1..3, Tab) narrow the
// search to apps, files or settings, as macOS's do. The arrows pick a row, Enter opens it, Ctrl+Enter
// shows a file in its folder, Esc clears the field and then closes; a click opens a row, a press outside
// closes.
// What was found, its rows and the picked one are spotlight::Results (ui/spotlight_results.h), measured by
// ui/spotlight_layout.h; this class keeps the window, the field, the file searches' requests, scrolling
// and the pointer, and calls ResultsChanged after every change of the rows.
#pragma once

#include "design_tokens.h"
#include "icon_image.h"
#include <array>
#include "motion.h"
#include "shell/app_catalog.h"
#include "shell/file_search.h"
#include "ui/kit.h"
#include "ui/spotlight_layout.h"
#include "ui/spotlight_results.h"
#include "ui/surface.h"
#include "ui/text_field.h"

#include <windows.h>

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

class Spotlight {
public:
    Spotlight(HINSTANCE instance, AppCatalog& catalog);
    ~Spotlight();
    Spotlight(const Spotlight&) = delete;
    Spotlight& operator=(const Spotlight&) = delete;

    // On the display of `work` (its work area, screen px); previous: where the focus goes back when
    // closed without opening anything.
    void Open(RECT work, HWND previous);
    void Toggle(RECT work, HWND previous);
    void Close();
    bool Visible() const { return surface_.Visible(); }
    ULONGLONG LastClosed() const { return lastClosed_; }
    void SetRadius(float dip) { radius_ = dip; }
    void SetIncludeWsl(bool on);
    void Refresh(); // the catalog changed: the apps, an icon
    std::function<void()> onEnhance; // a hint under the files (enhanced search, WSL): the settings' Spotlight page

    using Kind = spotlight::Kind;
    using Scope = spotlight::Scope;
    using Source = spotlight::Source;
    using Result = spotlight::Result;
    using Row = spotlight::Row;

private:
// Paint and input constants (DIP); panel/list geometry lives in ui/spotlight_layout.h.
    static constexpr float kIcon = design::kIconLgBox;
    static constexpr float kFromTop = 0.14f; // of the work area, where the field sits
    static constexpr UINT kQueryDelayMs = 40; // the files are asked once the typing pauses this long
    static constexpr size_t kFilesMax = 200;
    static constexpr float kScopeR = design::kControlChipHeight / 2, kScopeStep = design::kControlChipHeight + design::kSpaceXs,
                           kAnswerText = design::kTypeTitle;
    static constexpr float kScrollHitW = design::kControlScrollbarHit;
    static constexpr float kScrollWheelRows = 2.5f;
// The buttons at the field's end, after macOS's: apps, files, settings.
    static constexpr std::array<Icon, 3> kScopeIcons{Icon::LayoutGrid, Icon::Folder, Icon::Settings};
    static constexpr std::array<const wchar_t*, 3> kScopeHints{L"Search Apps", L"Search Files", L"Search Settings"};
    static constexpr size_t kMaxQuery = 200;

    static constexpr UINT_PTR kCaretTimer = 0x5350, kQueryTimer = 0x5351, kCloseTimer = 0x5352, kScrollFadeTimer = 0x5353;
    static constexpr UINT kOutsideClickMsg = WM_APP + 0x53; // a button pressed anywhere (KeyboardHook's mouse watcher)
    static constexpr UINT kIconMsg = WM_APP + 0x54;         // wake when iconResults_ is non-empty
    static constexpr UINT kFilesMsg = WM_APP + 0x55;        // wParam: a file search's id (FileSearch)

    struct IconJob {
        std::wstring path;
        int px = 0;
    };
    struct IconRead {
        std::wstring path;
        int px = 0;
        IconImage image;
    };
    struct CachedFileIcon {
        IconImage image;
        int px = 0;
    };

    void Paint(Canvas& c);
    void PaintField(Canvas& c, const Theme& t);
    void PaintRows(Canvas& c, const Theme& t, const spotlight::FrameLayout& frame);
    void PaintHeaderRow(Canvas& c, const Theme& t, size_t index, const Row& row, float y, float plateR);
    void PaintResultRow(Canvas& c, const Theme& t, size_t index, float y, float plateR);
    void PaintScrollbar(Canvas& c, const Theme& t);
    void PaintFooter(Canvas& c, const Theme& t, const spotlight::FrameLayout& frame);
    void PaintIcon(Canvas& c, const Theme& t, const Result& r, D2D1_RECT_F at);
    void PaintRowBody(Canvas& c, const Theme& t, const Result& r, D2D1_RECT_F at, D2D1_COLOR_F ink, D2D1_COLOR_F sub, bool picked);
    bool Message(UINT m, WPARAM w, LPARAM l, LRESULT& result);
    bool MouseMessage(UINT m, WPARAM w, LPARAM l, POINT pt, LRESULT& result);
    bool OnTimer(WPARAM id);
    void OnMouseMove(POINT pt);
    void OnMouseDown(POINT pt);
    bool Key(WPARAM key);
    void QueryChanged();
    void QueryChanged(Scope scope, Source source);
    spotlight::Context SearchContext(std::wstring_view query, Scope scope, Source source) const;
    void ResultsChanged(bool noteScroll = false);
    void AskFiles();
    bool FilterShown() const;
    void SetScope(Scope scope);   // that one, or all again when it already is
    void SetSource(Source source);
    D2D1_RECT_F ScopeButton(int i) const; // i: Apps, Files, Settings less one
    int ScopeAt(POINT pt) const;
    int SourceAt(POINT pt) const;
    void PaintScopes(Canvas& c, const Theme& t);
    void PaintSources(Canvas& c, const Theme& t);
    void OnFiles(uint32_t id);
    void ToggleSection(uint8_t section);
    int HeaderActionAt(POINT pt) const;
    void Select(int row); // a result's row (headers skipped), kept in view
    void Move(int delta);
    void OpenRow(int row, bool reveal);
    int RowAt(POINT pt) const;
    bool ScrollbarThumbRect(float& trackTop, float& trackBottom, float& thumbTop, float& thumbH) const;
    bool OnScrollbar(POINT pt) const;
    void NoteScrollActivity(double durationMs = 950.0);
    void DragScrollTo(float dipY);
    // Where a result is on disk (a file, a folder, an app's program or shortcut); empty when nowhere (a
    // packaged app, a setting). Such a row has a button at its end that shows it in File Explorer.
    static std::wstring LocationOf(const Result& r);
    static D2D1_RECT_F RevealButton(float rowTop, float plateRight);
    bool OnReveal(POINT pt, int row) const;
    void OutsideMouseDown(POINT screen);
    void Finish();
    void Publish(); // the glass's shape and the window's region, at the height shown
    void IconWorker(HWND ui);
    void WantIcon(const std::wstring& path);
    void OnIconsReady();
    void QueueReveal(std::wstring path);
    void QueueRecentAdd(std::wstring path);

    Surface surface_;
    AppCatalog& catalog_;
    kit::TextField field_;
    HWND previous_ = nullptr;
    float radius_ = 24, w_ = 0, maxH_ = 0, maxListH_ = 600;
    float shownH_ = 0;      // the glass's height, following TargetHeight
    double lastPaint_ = 0;
    std::unique_ptr<filesearch::FileSearch> fileSearch_; // started at the first opening
    uint32_t fileQuery_ = 0;                             // the search whose answer is wanted
    bool includeWsl_ = true, wslInstalled_ = false;
    bool closing_ = false;
    ULONGLONG lastClosed_ = 0;
    spotlight::Results results_;
    spotlight::ContentLayout content_;
    std::vector<D2D1_RECT_F> headerActionRects_;
    std::array<D2D1_RECT_F, 3> sourceRects_{};
    int scopeHover_ = -1, sourceHover_ = -1;
    int hover_ = -1, headerActionHover_ = -1;
    bool revealHover_ = false; // the pointer is on hover_'s reveal button
    float scroll_ = 0, scrollTarget_ = 0;
    double scrollActiveUntil_ = 0;
    bool scrollHover_ = false, scrollDragging_ = false;
    float scrollDragOffset_ = 0;
    motion::Follow scrollBarVis_;
    bool tracking_ = false;
    int mouseWatcherToken_ = 0;
    int iconPx_ = 0;
    std::vector<std::pair<std::wstring, int>> visibleIcons_;
    kit::States states_;
    uint64_t iconGeneration_ = 0; // the pack generation the drawn app icons belong to
    // File icons and Explorer reveals, run off the UI thread.
    std::map<std::wstring, CachedFileIcon> fileIcons_;
    std::mutex iconMu_;
    std::condition_variable iconCv_;
    std::deque<IconJob> iconJobs_;
    std::deque<IconRead> iconResults_;
    std::deque<std::wstring> revealJobs_;
    std::deque<std::wstring> recentAddJobs_;
    bool iconStop_ = false;
    std::thread iconThread_;
};

} // namespace atrium
