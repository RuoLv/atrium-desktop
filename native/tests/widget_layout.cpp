#include "shell/desktop_shelf.h"
#include "ui/desktop_widgets.h"
#include "ui/now_playing_card.h"
#include "ui/widget_faces.h"

#include <gtest/gtest.h>

using namespace atrium;

TEST(WidgetLayoutTest, GeometryChangesKeepPerDisplayOptions)
{
    WidgetDisplay right{L"right"};
    right.onRight = true;
    right.menuBar = true;
    right.stageSide = -1;
    const RECT bounds{100, 0, 2020, 1080};
    auto refreshed = right.WithGeometry({nullptr, right.id, bounds, bounds, false});
    ASSERT_TRUE(refreshed.onRight && refreshed.menuBar);
    EXPECT_EQ(refreshed.stageSide, -1);
    refreshed.scale = 1.f;
    const RECT first = WidgetDisplayCellRect(refreshed, 0, 0, WidgetSize::Small);
    EXPECT_GT(first.left, 1600);
    EXPECT_EQ(first.top, 48);
}

TEST(WidgetLayoutTest, OptionsSurviveRestartAndCopiedScreensAreIndependent)
{
    WidgetLayoutData data;
    ASSERT_TRUE(ParseWidgetLayoutJson(LR"({"widgets":[
      {"id":"12ab34cd","kind":"weathercalendar","size":"large","lunar":false,"place":{"mode":"manual","city":"Tokyo","timezone":"Tokyo Standard Time"}},
      {"id":"76543210","kind":"system","size":"medium","drive":"D:","metrics":["gpu","gpu","other","memory"]}]})",
                                      L"main", data));
    WidgetLayoutData restored;
    ASSERT_TRUE(ParseWidgetLayoutJson(SerializeWidgetLayoutJson(data), L"main", restored));
    ASSERT_EQ(restored.widgets.size(), 2u);
    const auto& calendar = restored.widgets[0];
    EXPECT_EQ(calendar.kind, WidgetKind::WeatherCalendar);
    EXPECT_FALSE(calendar.content.lunar);
    EXPECT_EQ(calendar.content.id, L"12ab34cd");
    const WidgetLocationConfig tokyo{.manual = true, .city = L"Tokyo", .timezone = L"Tokyo Standard Time"};
    EXPECT_EQ(calendar.content.location, tokyo);
    const auto copy = CopyWidgetContent(calendar.content);
    EXPECT_TRUE(copy.id.empty());
    EXPECT_EQ(copy.location, calendar.content.location);
    EXPECT_EQ(restored.widgets[1].content.drive, L"D:");
    EXPECT_EQ(restored.widgets[1].content.metrics, (std::vector<std::wstring>{L"gpu", L"memory"}));
}

TEST(WidgetLayoutTest, ReconnectMovesLayoutEvenWhenBothPathsWereSeeded)
{
    WidgetLayoutData layout;
    layout.seededDisplays = {L"internal", L"old", L"new"};
    layout.widgets = {{WidgetKind::Notes, WidgetSize::Small, 2, 3, L"old", {}}, {WidgetKind::Calendar, WidgetSize::Medium, 0, 1, L"old", {}}};
    layout.widgets.front().content.text = L"keep me";
    const std::vector<WidgetDisplay> screens{{L"internal"}, {L"new"}};
    auto identity = [](const std::wstring& id) { return std::vector<BYTE>{BYTE(id == L"internal" ? 1 : 2)}; };
    ASSERT_TRUE(RebindWidgetDisplays(layout.widgets, screens, identity));
    EXPECT_FALSE(SeedMissingWidgetDisplays(layout.widgets, layout.seededDisplays, screens, L"internal", true));
    WidgetLayoutData restored;
    ASSERT_TRUE(ParseWidgetLayoutJson(SerializeWidgetLayoutJson(layout), L"internal", restored));
    ASSERT_EQ(restored.widgets.size(), 2u);
    EXPECT_EQ(restored.widgets.front().display, L"new");
    EXPECT_EQ(restored.widgets.front().content.text, L"keep me");
    EXPECT_EQ(restored.widgets.front().col, 2);
    EXPECT_EQ(restored.widgets.front().row, 3);
    EXPECT_EQ(restored.widgets.back().display, L"new");
    EXPECT_EQ(restored.widgets.back().size, WidgetSize::Medium);
    EXPECT_FALSE(RebindWidgetDisplays(restored.widgets, screens, identity));
}

TEST(WidgetLayoutTest, ReconnectNeverMergesOrGuessesBetweenLayouts)
{
    std::vector<WidgetRecord> widgets{{WidgetKind::Clock, WidgetSize::Small, 0, 0, L"old", {}}};
    auto same = [](const std::wstring&) { return std::vector<BYTE>{1}; };
    EXPECT_FALSE(RebindWidgetDisplays(widgets, {{L"new"}}, [](const std::wstring&) { return std::vector<BYTE>{}; }));
    EXPECT_FALSE(RebindWidgetDisplays(widgets, {{L"new"}, {L"other"}}, same));
    widgets.push_back({WidgetKind::Notes, WidgetSize::Small, 1, 1, L"other", {}});
    EXPECT_FALSE(RebindWidgetDisplays(widgets, {{L"new"}}, same));
    EXPECT_FALSE(
        RebindWidgetDisplays(widgets, {{L"other"}, {L"internal"}}, [](const std::wstring& id) { return std::vector<BYTE>{BYTE(id == L"internal" ? 1 : 2)}; }));
    EXPECT_EQ(widgets.front().display, L"old");
    EXPECT_EQ(widgets.back().display, L"other");
}

// The card's own numbers come back from the shared layout, so the music widget draws its rows.
TEST(WidgetLayoutTest, NowPlayingLayoutIsTheCard)
{
    const NowPlayingLayout l = NowPlayingLayoutFor(360, 150, 14);
    EXPECT_FLOAT_EQ(l.art, 52);
    EXPECT_FLOAT_EQ(l.artRadius, 12);
    EXPECT_FLOAT_EQ(l.textX, 78);
    EXPECT_FLOAT_EQ(l.barsRight, 340);
    EXPECT_FLOAT_EQ(l.barsY, 40);
    EXPECT_FLOAT_EQ(l.trackY, 82);
    EXPECT_FLOAT_EQ(l.controlsY, 116);
}

// In a medium cell everything stays inside the widgets' padding.
TEST(WidgetLayoutTest, NowPlayingLayoutFitsTheMediumCell)
{
    const float w = WidgetWidth(WidgetSize::Medium), h = WidgetHeight(WidgetSize::Medium);
    const NowPlayingLayout l = NowPlayingLayoutFor(w, h, 16);
    EXPECT_FLOAT_EQ(l.Art().left, 16);
    EXPECT_FLOAT_EQ(l.Art().top, 16);
    EXPECT_FLOAT_EQ(l.controlsY + l.playR, h - 16);
    EXPECT_GT(l.trackY, l.Art().bottom);
    EXPECT_LT(l.trackY, l.controlsY - l.playR);
    EXPECT_LE(l.Control(1).x + l.playR, w - 16);
}

// The organizers' rows divide what their header leaves exactly: whole rows, no part of one.
TEST(WidgetLayoutTest, ShelfRowsFillTheirCell)
{
    EXPECT_FALSE(WidgetSupports(WidgetKind::DeskFiles, WidgetSize::Small));
    EXPECT_TRUE(WidgetSupports(WidgetKind::DeskFiles, WidgetSize::Medium));
    EXPECT_TRUE(WidgetSupports(WidgetKind::DeskFiles, WidgetSize::Large));
    EXPECT_TRUE(WidgetSupports(WidgetKind::DeskApps, WidgetSize::Small));
    EXPECT_TRUE(WidgetSupports(WidgetKind::DeskApps, WidgetSize::Medium));
    EXPECT_TRUE(WidgetSupports(WidgetKind::DeskApps, WidgetSize::Large));
    for (WidgetKind kind : {WidgetKind::DeskFiles, WidgetKind::DeskApps}) {
        for (WidgetSize size : {WidgetSize::Small, WidgetSize::Medium, WidgetSize::Large}) {
            if (!WidgetSupports(kind, size))
                continue;
            for (bool hideNames : {false, true}) {
                const float row = ShelfRowHeight(kind, size, hideNames), h = WidgetHeight(size);
                EXPECT_GT(row, 40.f);
                EXPECT_LE(row, h - 32);
            }
        }
    }
}

TEST(DesktopShelfTest, SortsTheDesktopByKind)
{
    EXPECT_EQ(ShelfKindOf(L"Steam.lnk", false), ShelfKind::App);
    EXPECT_EQ(ShelfKindOf(L"Site.URL", false), ShelfKind::App);
    EXPECT_EQ(ShelfKindOf(L"Report.docx", false), ShelfKind::Document);
    EXPECT_EQ(ShelfKindOf(L"Budget.et", false), ShelfKind::Document);
    EXPECT_EQ(ShelfKindOf(L"photo.HEIC", false), ShelfKind::Picture);
    EXPECT_EQ(ShelfKindOf(L"backup.7z", false), ShelfKind::Archive);
    EXPECT_EQ(ShelfKindOf(L"notes", false), ShelfKind::Other);
    EXPECT_EQ(ShelfKindOf(L"Projects.zip", true), ShelfKind::Folder); // a folder whatever its name
}

TEST(DesktopShelfTest, ShelfRemoveAndRestoreDesktopAndPinnedItems)
{
    const std::vector<ShelfItem> shelf{
        {L"Notes", L"C:\\Users\\Demo\\Desktop\\notes.txt", false, ShelfKind::Document, 1, nullptr},
        {L"Photo", L"C:\\Users\\Demo\\Desktop\\pic.png", false, ShelfKind::Picture, 1, nullptr},
        {L"Tool", L"C:\\Users\\Demo\\Desktop\\Tool.lnk", false, ShelfKind::App, 1, nullptr},
        {L"Report", L"D:\\Work\\report.docx", true, ShelfKind::Document, 1, nullptr},
    };
    WidgetContent content;
    content.pins.push_back({L"D:\\Work\\report.docx", L"Report"});

    auto vis = ShelfVisibleItems(WidgetKind::DeskFiles, content, shelf);
    ASSERT_EQ(vis.size(), 3u);
    EXPECT_EQ(vis[0], 0u);
    EXPECT_EQ(vis[1], 1u);
    EXPECT_EQ(vis[2], 3u);

    // Removing a desktop item records it in `hidden`; removing a pinned external item erases it from `pins`.
    ShelfRemoveItem(content, L"c:\\users\\demo\\desktop\\notes.txt", true, 200);
    ShelfRemoveItem(content, L"d:\\work\\report.docx", false, 200);
    EXPECT_TRUE(content.pins.empty());
    ASSERT_EQ(content.hidden.size(), 1u);

    vis = ShelfVisibleItems(WidgetKind::DeskFiles, content, shelf);
    ASSERT_EQ(vis.size(), 1u);
    EXPECT_EQ(vis[0], 1u);

    // Re-adding the hidden desktop item clears `hidden` and restores it.
    EXPECT_TRUE(ShelfAddPaths(WidgetKind::DeskFiles, content, {L"C:\\Users\\Demo\\Desktop\\notes.txt"}, 200));
    EXPECT_TRUE(content.hidden.empty());
    vis = ShelfVisibleItems(WidgetKind::DeskFiles, content, shelf);
    ASSERT_EQ(vis.size(), 2u);
}

TEST(DesktopShelfTest, ShelfDropAddsCrossBoxItemsAndClearsBlockingFilter)
{
    const std::vector<ShelfItem> shelf{
        {L"App", L"C:\\Users\\Demo\\Desktop\\App.lnk", false, ShelfKind::App, 1, nullptr},
        {L"Spec", L"C:\\Users\\Demo\\Desktop\\spec.md", false, ShelfKind::Document, 1, nullptr},
        {L"Photo", L"D:\\Media\\shot.jpg", true, ShelfKind::Picture, 1, nullptr},
    };

    WidgetContent filesBox;
    filesBox.text = L"pic"; // active Pictures filter
    EXPECT_TRUE(ShelfAddPaths(WidgetKind::DeskFiles, filesBox, {L"D:\\Media\\shot.jpg", L"d:\\media\\shot.jpg"}, 200));
    EXPECT_EQ(filesBox.pins.size(), 1u);
    EXPECT_EQ(filesBox.text, L"pic"); // compatible item preserves filter

    // Dropping a desktop .lnk (Other under DeskFiles filters) clears an incompatible filter and pins cross-box.
    EXPECT_TRUE(ShelfAddPaths(WidgetKind::DeskFiles, filesBox, {L"C:\\Users\\Demo\\Desktop\\App.lnk"}, 200));
    EXPECT_TRUE(filesBox.text.empty());
    auto filesVis = ShelfVisibleItems(WidgetKind::DeskFiles, filesBox, shelf);
    EXPECT_EQ(filesVis.size(), 3u);

    WidgetContent appsBox;
    EXPECT_TRUE(ShelfAddPaths(WidgetKind::DeskApps, appsBox, {L"C:\\Users\\Demo\\Desktop\\spec.md"}, 200));
    auto appsVis = ShelfVisibleItems(WidgetKind::DeskApps, appsBox, shelf);
    EXPECT_EQ(appsVis.size(), 2u);
}

TEST(DesktopShelfTest, ShelfDragReorderPersistsOrderAndPreservesHiddenFilterItems)
{
    const std::vector<ShelfItem> shelf{
        {L"DocA", L"C:\\Desktop\\a.docx", false, ShelfKind::Document, 1, nullptr},
        {L"PicB", L"C:\\Desktop\\b.png", false, ShelfKind::Picture, 1, nullptr},
        {L"DocC", L"C:\\Desktop\\c.docx", false, ShelfKind::Document, 1, nullptr},
        {L"DocD", L"C:\\Desktop\\d.docx", false, ShelfKind::Document, 1, nullptr},
    };
    WidgetContent content;
    content.order = {L"C:\\Desktop\\b.png", L"C:\\Desktop\\d.docx", L"C:\\Desktop\\a.docx", L"C:\\Desktop\\c.docx"};
    content.text = L"doc";

    auto vis = ShelfVisibleItems(WidgetKind::DeskFiles, content, shelf);
    ASSERT_EQ(vis, (std::vector<size_t>{3u, 0u, 2u}));
    std::vector<std::wstring> visiblePaths;
    visiblePaths.reserve(vis.size());
    for (size_t idx : vis)
        visiblePaths.push_back(shelf[idx].path);

    // Move first visible item (DocD) to last slot (index 2).
    ShelfReorder(content.order, visiblePaths, 0, 2, 400);
    vis = ShelfVisibleItems(WidgetKind::DeskFiles, content, shelf);
    EXPECT_EQ(vis, (std::vector<size_t>{0u, 2u, 3u}));

    // Switching back to All keeps PicB preserved in `order`.
    content.text.clear();
    const auto allVis = ShelfVisibleItems(WidgetKind::DeskFiles, content, shelf);
    EXPECT_EQ(allVis, (std::vector<size_t>{0u, 2u, 3u, 1u}));
}

namespace {

WidgetDisplay MakeWidgetDisplay(const wchar_t* id, LONG left, LONG top, LONG width, LONG height, bool primary = false, int stageSide = 0,
                                std::optional<BarEdge> barEdge = BarEdge::Bottom, float scale = 1.f)
{
    const RECT r{left, top, left + width, top + height};
    return {id, nullptr, r, r, primary, stageSide, barEdge, scale};
}

} // namespace

TEST(WidgetMultiDisplayTest, LegacyJsonWithoutDisplayMapsToDesktopDisplay)
{
    WidgetLayoutData data;
    const std::wstring legacy =
        LR"({"widgets":[{"kind":"clock","size":"small","col":0,"row":0},{"kind":"notes","size":"small","col":1,"row":0,"text":"hello"}]})";
    ASSERT_TRUE(ParseWidgetLayoutJson(legacy, L"disp-main", data));
    ASSERT_EQ(data.widgets.size(), 2u);
    EXPECT_EQ(data.widgets[0].display, L"disp-main");
    EXPECT_EQ(data.widgets[1].display, L"disp-main");
    EXPECT_EQ(data.widgets[1].content.text, L"hello");
    EXPECT_EQ(data.seededDisplays, (std::vector<std::wstring>{L"disp-main"}));
}

TEST(WidgetMultiDisplayTest, SeedingCopiesContentsOnceAndCompactsToSmallerGrid)
{
    const WidgetDisplay mainDisp = MakeWidgetDisplay(L"disp-main", 0, 0, 2560, 1440, true);
    const WidgetDisplay smallDisp = MakeWidgetDisplay(L"disp-small", 2560, 0, 1000, 720, false, 0, std::nullopt);
    const int smallCols = WidgetDisplayCols(smallDisp);
    const int smallRows = WidgetDisplayRows(smallDisp);
    ASSERT_LT(smallCols, WidgetDisplayCols(mainDisp));

    WidgetContent noteContent;
    noteContent.text = L"remember milk";
    WidgetContent remContent;
    remContent.items = {{L"buy coffee", false}, {L"ship it", true}};
    WidgetContent photoContent;
    photoContent.folder = L"D:\\Photos\\Trip";
    WidgetContent clockContent;
    clockContent.cities = {L"Beijing", L"Tokyo", L"London", L"New York"};
    WidgetContent shelfContent;
    shelfContent.pins = {{L"C:\\Work\\spec.md", L"spec"}};
    shelfContent.hidden = {L"C:\\Desktop\\skip.txt"};
    shelfContent.order = {L"C:\\Work\\spec.md"};
    shelfContent.hideNames = true;

    std::vector<WidgetRecord> widgets{
        {WidgetKind::Notes, WidgetSize::Small, 0, 0, L"disp-main", noteContent},   {WidgetKind::Reminders, WidgetSize::Medium, 1, 0, L"disp-main", remContent},
        {WidgetKind::Photos, WidgetSize::Small, 9, 4, L"disp-main", photoContent}, // outside smallDisp grid
        {WidgetKind::Clock, WidgetSize::Medium, 0, 1, L"disp-main", clockContent}, {WidgetKind::DeskFiles, WidgetSize::Large, 2, 1, L"disp-main", shelfContent},
    };
    std::vector<std::wstring> seeded{L"disp-main"};
    const std::vector<WidgetDisplay> displays{mainDisp, smallDisp};

    // Mode "desktop" must not seed secondary displays.
    EXPECT_FALSE(SeedMissingWidgetDisplays(widgets, seeded, displays, L"disp-main", false));
    EXPECT_EQ(widgets.size(), 5u);

    // Mode "all" seeds disp-small once with all widget contents and compacted coordinates.
    EXPECT_TRUE(SeedMissingWidgetDisplays(widgets, seeded, displays, L"disp-main", true));
    ASSERT_EQ(widgets.size(), 10u);
    EXPECT_NE(std::ranges::find(seeded, L"disp-small"), seeded.end());

    // Calling again is a no-op (no duplicate copy).
    EXPECT_FALSE(SeedMissingWidgetDisplays(widgets, seeded, displays, L"disp-main", true));
    EXPECT_EQ(widgets.size(), 10u);

    // Verify copied contents and in-bounds placement on disp-small.
    EXPECT_EQ(widgets[5].display, L"disp-small");
    EXPECT_EQ(widgets[5].content.text, L"remember milk");
    ASSERT_EQ(widgets[6].content.items.size(), 2u);
    EXPECT_EQ(widgets[6].content.items[1].text, L"ship it");
    EXPECT_TRUE(widgets[6].content.items[1].done);
    EXPECT_EQ(widgets[7].content.folder, L"D:\\Photos\\Trip");
    EXPECT_GE(widgets[7].col, 0);
    EXPECT_LT(widgets[7].col, smallCols);
    EXPECT_GE(widgets[7].row, 0);
    EXPECT_LT(widgets[7].row, smallRows);
    EXPECT_EQ(widgets[8].content.cities, clockContent.cities);
    ASSERT_EQ(widgets[9].content.pins.size(), 1u);
    EXPECT_EQ(widgets[9].content.pins[0].path, L"C:\\Work\\spec.md");
    EXPECT_EQ(widgets[9].content.hidden, shelfContent.hidden);
    EXPECT_EQ(widgets[9].content.order, shelfContent.order);
    EXPECT_TRUE(widgets[9].content.hideNames);
}

TEST(WidgetMultiDisplayTest, RemovedAllDisplayIsNotReSeededAndUnpluggedWidgetsSurvive)
{
    const WidgetDisplay d1 = MakeWidgetDisplay(L"disp-1", 0, 0, 1920, 1080, true);
    const WidgetDisplay d2 = MakeWidgetDisplay(L"disp-2", 1920, 0, 1920, 1080, false);
    const WidgetDisplay d3 = MakeWidgetDisplay(L"disp-3", 3840, 0, 1920, 1080, false);

    WidgetLayoutData saved;
    saved.widgets = {
        {WidgetKind::Clock, WidgetSize::Small, 0, 0, L"disp-1", {}},
        {WidgetKind::Notes, WidgetSize::Small, 2, 1, L"disp-3", {.text = L"external note"}},
    };
    // User removed all widgets from disp-2; disp-3 is currently unplugged.
    saved.seededDisplays = {L"disp-1", L"disp-2", L"disp-3"};

    const std::wstring jsonText = SerializeWidgetLayoutJson(saved);
    WidgetLayoutData reloaded;
    ASSERT_TRUE(ParseWidgetLayoutJson(jsonText, L"disp-1", reloaded));
    ASSERT_EQ(reloaded.widgets.size(), 2u);

    // Reconnecting with disp-1 and disp-2 (disp-3 unplugged): disp-2 must stay empty, disp-3's widget stays kept.
    EXPECT_FALSE(SeedMissingWidgetDisplays(reloaded.widgets, reloaded.seededDisplays, {d1, d2}, L"disp-1", true));
    EXPECT_EQ(reloaded.widgets.size(), 2u);
    EXPECT_TRUE(std::ranges::none_of(reloaded.widgets, [](const WidgetRecord& w) { return w.display == L"disp-2"; }));
    auto it3 = std::ranges::find_if(reloaded.widgets, [](const WidgetRecord& w) { return w.display == L"disp-3"; });
    ASSERT_NE(it3, reloaded.widgets.end());
    EXPECT_EQ(it3->col, 2);
    EXPECT_EQ(it3->row, 1);
    EXPECT_EQ(it3->content.text, L"external note");

    // Plugging disp-3 back in does not re-seed it; its widget remains untouched.
    EXPECT_FALSE(SeedMissingWidgetDisplays(reloaded.widgets, reloaded.seededDisplays, {d1, d2, d3}, L"disp-1", true));
    EXPECT_EQ(reloaded.widgets.size(), 2u);
}

TEST(WidgetMultiDisplayTest, CrossDisplayDropTargetChoiceAndFullDisplayFallback)
{
    const WidgetDisplay left = MakeWidgetDisplay(L"disp-left", 0, 0, 1920, 1080, true, -1, BarEdge::Bottom, 1.f);
    // Small secondary display that fits exactly 2x1 small cells (420x300 without bar/stage).
    const WidgetDisplay right = MakeWidgetDisplay(L"disp-right", 1920, 0, 420, 300, false, 0, std::nullopt, 1.f);
    ASSERT_EQ(WidgetDisplayCols(right), 2);
    ASSERT_EQ(WidgetDisplayRows(right), 1);
    EXPECT_LT(WidgetDisplayCols(left), WidgetDisplayCols(MakeWidgetDisplay(L"disp-nostage", 0, 0, 1920, 1080, true, 0, BarEdge::Bottom, 1.f)));

    const RECT dropAtRightCell0 = WidgetDisplayCellRect(right, 0, 0, WidgetSize::Small);
    const POINT releaseRight0{(dropAtRightCell0.left + dropAtRightCell0.right) / 2, (dropAtRightCell0.top + dropAtRightCell0.bottom) / 2};

    // Free cell on disp-right: moves to (0, 0).
    WidgetDropTarget moved = ResolveWidgetDropTarget({left, right}, L"disp-left", 1, 1, WidgetSize::Small, dropAtRightCell0, releaseRight0, {});
    EXPECT_EQ(moved.display, L"disp-right");
    EXPECT_EQ(moved.col, 0);
    EXPECT_EQ(moved.row, 0);
    EXPECT_TRUE(moved.changed);

    // Cell (0, 0) on disp-right is occupied: snaps to nearest free cell (1, 0).
    const std::vector<WidgetPlacement> oneOccupied{{L"disp-right", WidgetSize::Small, 0, 0}};
    WidgetDropTarget shifted = ResolveWidgetDropTarget({left, right}, L"disp-left", 1, 1, WidgetSize::Small, dropAtRightCell0, releaseRight0, oneOccupied);
    EXPECT_EQ(shifted.display, L"disp-right");
    EXPECT_EQ(shifted.col, 1);
    EXPECT_EQ(shifted.row, 0);
    EXPECT_TRUE(shifted.changed);

    // disp-right is completely full: goes back to original display and cell.
    const std::vector<WidgetPlacement> allOccupied{
        {L"disp-right", WidgetSize::Small, 0, 0},
        {L"disp-right", WidgetSize::Small, 1, 0},
    };
    WidgetDropTarget reverted = ResolveWidgetDropTarget({left, right}, L"disp-left", 1, 1, WidgetSize::Small, dropAtRightCell0, releaseRight0, allOccupied);
    EXPECT_EQ(reverted.display, L"disp-left");
    EXPECT_EQ(reverted.col, 1);
    EXPECT_EQ(reverted.row, 1);
    EXPECT_FALSE(reverted.changed);

    // Mode "desktop" (only disp-left active): releasing over disp-right stays on disp-left.
    WidgetDropTarget desktopOnly = ResolveWidgetDropTarget({left}, L"disp-left", 1, 1, WidgetSize::Small, dropAtRightCell0, releaseRight0, {});
    EXPECT_EQ(desktopOnly.display, L"disp-left");
}

TEST(WidgetLayoutTest, MenuBarAndBarReserveKeepWidgetPositionsStableAcrossVisibilityModes)
{
    // 100% DPI: MenuBar (24 DIP) + kWidgetMargin (24 DIP) = 48 DIP from monitor top,
    // identical whether the MenuBar holds a top AppBar (always visible) or releases it (fullscreen / auto-hide).
    const RECT mon{0, 0, 1920, 1080};
    const WidgetDisplay visibleBars{L"d", nullptr, mon, RECT{0, 24, 1920, 996}, true, 0, BarEdge::Bottom, 1.f, true};
    const WidgetDisplay autoHideBars{L"d", nullptr, mon, mon, true, 0, BarEdge::Bottom, 1.f, true};
    const WidgetDisplay noMenuBar{L"d", nullptr, mon, mon, true, 0, BarEdge::Bottom, 1.f, false};

    const RECT waVis = WidgetDisplayWorkArea(visibleBars);
    const RECT waAuto = WidgetDisplayWorkArea(autoHideBars);
    EXPECT_TRUE(EqualRect(&waVis, &waAuto));
    EXPECT_EQ(waVis.top, 24);
    EXPECT_EQ(waVis.bottom, 1080 - 90);
    EXPECT_EQ(WidgetDisplayRows(visibleBars), WidgetDisplayRows(autoHideBars));

    const RECT topVis = WidgetDisplayCellRect(visibleBars, 0, 0, WidgetSize::Small);
    const RECT topAuto = WidgetDisplayCellRect(autoHideBars, 0, 0, WidgetSize::Small);
    const RECT topNoMenu = WidgetDisplayCellRect(noMenuBar, 0, 0, WidgetSize::Small);
    EXPECT_TRUE(EqualRect(&topVis, &topAuto));
    EXPECT_EQ(topVis.top, 48);
    EXPECT_EQ(topNoMenu.top, 24);

    // 150% DPI on a negative-coordinate secondary display: top row sits at monitor.top + 72 px (48 DIP).
    const RECT secMon{-2560, 0, 0, 1600};
    const WidgetDisplay secVis{L"s", nullptr, secMon, RECT{-2560, 36, 0, 1474}, false, 0, BarEdge::Bottom, 1.5f, true, true, true};
    const WidgetDisplay secAuto{L"s", nullptr, secMon, secMon, false, 0, BarEdge::Bottom, 1.5f, true, true, true};
    const RECT secTopVis = WidgetDisplayCellRect(secVis, 0, 0, WidgetSize::Small);
    const RECT secTopAuto = WidgetDisplayCellRect(secAuto, 0, 0, WidgetSize::Small);
    EXPECT_TRUE(EqualRect(&secTopVis, &secTopAuto));
    EXPECT_EQ(secTopVis.top, 72);

    // Side bar edges also avoid double-deduction when work area already excludes the bar AppBar.
    const WidgetDisplay leftVis{L"l", nullptr, mon, RECT{84, 24, 1920, 1080}, true, 0, BarEdge::Left, 1.f, true};
    const WidgetDisplay leftAuto{L"l", nullptr, mon, mon, true, 0, BarEdge::Left, 1.f, true};
    const RECT waLeftVis = WidgetDisplayWorkArea(leftVis);
    const RECT waLeftAuto = WidgetDisplayWorkArea(leftAuto);
    EXPECT_TRUE(EqualRect(&waLeftVis, &waLeftAuto));
    EXPECT_EQ(waLeftVis.left, 90);
    EXPECT_EQ(waLeftVis.top, 24);
}
