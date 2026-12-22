#include "localization.h"
#include "shell/clipboard_history.h"
#include "shell/recent_files.h"
#include "ui/sidebar_model.h"

#include <gtest/gtest.h>

namespace atrium {
namespace {

using namespace sidebar;

constexpr int64_t kTicksPerMinute = 60LL * 10'000'000LL;
constexpr int64_t kTicksPerHour = 60LL * kTicksPerMinute;

class SidebarModelTest : public ::testing::Test {
protected:
    void SetUp() override { SetLanguage(L"en"); }
};

TEST_F(SidebarModelTest, LayoutSingleTwoAndThreeSections)
{
    SectionConfig one;
    one.enabled = {true, false, false};
    const Layout l1 = ComputeLayout(one, 16.f, 16.f, kContentWidth, 900.f);
    EXPECT_TRUE(l1.sections[0].visible);
    EXPECT_FALSE(l1.sections[1].visible);
    EXPECT_FALSE(l1.sections[2].visible);
    EXPECT_TRUE(l1.splitters.empty());
    EXPECT_FLOAT_EQ(l1.sections[0].header.top, 16.f);
    EXPECT_FLOAT_EQ(l1.sections[0].header.bottom, 16.f + kHeaderH);
    EXPECT_FLOAT_EQ(l1.sections[0].body.top, 16.f + kHeaderH);
    EXPECT_FLOAT_EQ(l1.sections[0].body.bottom, 916.f);

    SectionConfig two;
    two.enabled = {true, true, false};
    two.weights = {5.f, 5.f, 2.f};
    const Layout l2 = ComputeLayout(two, 16.f, 16.f, kContentWidth, 800.f);
    ASSERT_EQ(l2.splitters.size(), 1u);
    EXPECT_EQ(l2.splitters[0].above, Section::Clipboard);
    EXPECT_EQ(l2.splitters[0].below, Section::Recent);
    EXPECT_TRUE(l2.splitters[0].draggable);
    const float h0 = l2.sections[0].body.bottom - l2.sections[0].body.top;
    const float h1 = l2.sections[1].body.bottom - l2.sections[1].body.top;
    EXPECT_NEAR(h0, h1, 1.f);
    EXPECT_NEAR(l2.sections[1].body.bottom, 816.f, 1.f);

    SectionConfig three;
    const Layout l3 = ComputeLayout(three, 16.f, 16.f, kContentWidth, 900.f);
    ASSERT_EQ(l3.splitters.size(), 2u);
    const float cH = l3.sections[0].body.bottom - l3.sections[0].body.top;
    const float rH = l3.sections[1].body.bottom - l3.sections[1].body.top;
    const float sH = l3.sections[2].body.bottom - l3.sections[2].body.top;
    EXPECT_GT(cH, rH);
    EXPECT_GT(rH, sH);
    EXPECT_GE(sH, kShelfMinBodyH - 0.5f);
    EXPECT_NEAR(l3.sections[2].body.bottom, 916.f, 1.f);
}

TEST_F(SidebarModelTest, LayoutCollapsedSectionYieldsHeightAndDisablesSplitter)
{
    SectionConfig cfg;
    cfg.collapsed = {false, true, false};
    const Layout l = ComputeLayout(cfg, 16.f, 16.f, kContentWidth, 900.f);
    ASSERT_EQ(l.splitters.size(), 2u);
    EXPECT_FALSE(l.splitters[0].draggable);
    EXPECT_FALSE(l.splitters[1].draggable);
    EXPECT_FLOAT_EQ(l.sections[1].body.bottom - l.sections[1].body.top, 0.f);
    EXPECT_GT(l.sections[0].body.bottom - l.sections[0].body.top, 450.f);
    EXPECT_GT(l.sections[2].body.bottom - l.sections[2].body.top, 150.f);
    EXPECT_NEAR(l.sections[2].body.bottom, 916.f, 1.f);
}

TEST_F(SidebarModelTest, LayoutDragSplitterRespectsMinimumsAndKeepsThirdSection)
{
    SectionConfig cfg;
    const Layout before = ComputeLayout(cfg, 16.f, 16.f, kContentWidth, 900.f);
    const float shelfBefore = before.sections[2].body.bottom - before.sections[2].body.top;

    // Drag first splitter down past Recent's minimum height.
    cfg.weights = DragSplitter(cfg, before, 0, 500.f);
    const Layout after = ComputeLayout(cfg, 16.f, 16.f, kContentWidth, 900.f);
    const float recentAfter = after.sections[1].body.bottom - after.sections[1].body.top;
    const float shelfAfter = after.sections[2].body.bottom - after.sections[2].body.top;
    EXPECT_NEAR(recentAfter, MinBodyHeight(Section::Recent), 1.f);
    EXPECT_NEAR(shelfAfter, shelfBefore, 1.f);

    // Drag second splitter down past Shelf's minimum height (must keep at least one row of tiles).
    const Layout mid = ComputeLayout(cfg, 16.f, 16.f, kContentWidth, 900.f);
    cfg.weights = DragSplitter(cfg, mid, 1, 500.f);
    const Layout clamped = ComputeLayout(cfg, 16.f, 16.f, kContentWidth, 900.f);
    const float shelfClamped = clamped.sections[2].body.bottom - clamped.sections[2].body.top;
    EXPECT_NEAR(shelfClamped, kShelfMinBodyH, 1.f);
}

TEST_F(SidebarModelTest, RecentGroupDateBoundaries)
{
    // Wednesday 2026-04-15 (dayOfWeek = 3)
    const LocalDateTime wed{2026, 4, 15, 14, 30, 3};
    EXPECT_EQ(ClassifyRecentGroup({2026, 4, 15, 0, 5, 3}, wed), RecentGroup::Today);
    EXPECT_EQ(ClassifyRecentGroup({2026, 4, 14, 23, 59, 2}, wed), RecentGroup::Yesterday);
    EXPECT_EQ(ClassifyRecentGroup({2026, 4, 13, 9, 0, 1}, wed), RecentGroup::ThisWeek); // Monday of same week
    EXPECT_EQ(ClassifyRecentGroup({2026, 4, 12, 23, 59, 0}, wed), RecentGroup::Earlier); // Sunday of prior week

    // Monday 2026-04-13 (dayOfWeek = 1): yesterday is Sunday (prior week), nothing in ThisWeek.
    const LocalDateTime mon{2026, 4, 13, 10, 0, 1};
    EXPECT_EQ(ClassifyRecentGroup({2026, 4, 13, 8, 0, 1}, mon), RecentGroup::Today);
    EXPECT_EQ(ClassifyRecentGroup({2026, 4, 12, 20, 0, 0}, mon), RecentGroup::Yesterday);
    EXPECT_EQ(ClassifyRecentGroup({2026, 4, 11, 20, 0, 6}, mon), RecentGroup::Earlier);

    // Sunday 2026-04-19 (dayOfWeek = 0): Monday 13th through Friday 17th belong to ThisWeek.
    const LocalDateTime sun{2026, 4, 19, 18, 0, 0};
    EXPECT_EQ(ClassifyRecentGroup({2026, 4, 18, 12, 0, 6}, sun), RecentGroup::Yesterday);
    EXPECT_EQ(ClassifyRecentGroup({2026, 4, 13, 0, 0, 1}, sun), RecentGroup::ThisWeek);
    EXPECT_EQ(ClassifyRecentGroup({2026, 4, 12, 23, 59, 0}, sun), RecentGroup::Earlier);

    // Year boundary: 2026-01-01 (Thursday) vs 2025-12-31 (Wednesday).
    const LocalDateTime jan1{2026, 1, 1, 9, 0, 4};
    EXPECT_EQ(ClassifyRecentGroup({2025, 12, 31, 23, 55, 3}, jan1), RecentGroup::Yesterday);
    EXPECT_EQ(ClassifyRecentGroup({2025, 12, 29, 12, 0, 1}, jan1), RecentGroup::ThisWeek);
    EXPECT_EQ(ClassifyRecentGroup({2025, 12, 28, 12, 0, 0}, jan1), RecentGroup::Earlier);
}

TEST_F(SidebarModelTest, RelativeTimeFormatting)
{
    const int64_t nowFt = 134'000'000'000'000'000LL;
    const LocalDateTime now{2026, 12, 17, 15, 30, 4};

    EXPECT_EQ(FormatRelativeTime(nowFt - 10 * kTicksPerMinute / 60, nowFt, now, now), L"1m ago");
    EXPECT_EQ(FormatRelativeTime(nowFt - 25 * kTicksPerMinute, nowFt, {2026, 12, 17, 15, 5, 4}, now), L"25m ago");
    EXPECT_EQ(FormatRelativeTime(nowFt - 5 * kTicksPerHour, nowFt, {2026, 12, 17, 10, 24, 4}, now), L"10:24");
    EXPECT_EQ(FormatRelativeTime(nowFt - 29 * kTicksPerHour, nowFt, {2026, 12, 16, 10, 24, 3}, now), L"Yesterday 10:24");
    EXPECT_EQ(FormatRelativeTime(nowFt - 300 * kTicksPerHour, nowFt, {2026, 12, 3, 9, 5, 4}, now), L"Dec 3");
    EXPECT_EQ(FormatRelativeTime(nowFt - 5000 * kTicksPerHour, nowFt, {2026, 5, 5, 8, 0, 2}, now), L"May 5");
}

TEST_F(SidebarModelTest, ClipboardAndRecentPureHelpers)
{
    EXPECT_EQ(clipboard::ClipTextPreview(L"a\r\nb\rc", 100), L"a\nb\nc");
    EXPECT_EQ(clipboard::ClipTextPreview(L"abcdef", 4), L"abcd");
    // Must not cut a UTF-16 surrogate pair in half when truncating.
    const std::wstring emoji = L"ab\xD83D\xDE00z";
    EXPECT_EQ(clipboard::ClipTextPreview(emoji, 3), L"ab");
    EXPECT_EQ(clipboard::ClipTextPreview(emoji, 4), L"ab\xD83D\xDE00");

    EXPECT_EQ(clipboard::FitImageBounds(120, 80, 352, 160), std::pair(120, 80));
    EXPECT_EQ(clipboard::FitImageBounds(704, 320, 352, 160), std::pair(352, 160));
    EXPECT_EQ(clipboard::FitImageBounds(1600, 400, 352, 160), std::pair(352, 88));
    EXPECT_EQ(clipboard::FitImageBounds(400, 800, 352, 160), std::pair(80, 160));

    const auto [name, folder] = recent::SplitFileNameAndFolder(L"C:\\Users\\Alice\\Docs\\report.pdf");
    EXPECT_EQ(name, L"report.pdf");
    EXPECT_EQ(folder, L"C:\\Users\\Alice\\Docs");

    const auto [rootName, rootFolder] = recent::SplitFileNameAndFolder(L"D:\\notes.txt");
    EXPECT_EQ(rootName, L"notes.txt");
    EXPECT_EQ(rootFolder, L"D:\\");

    EXPECT_TRUE(recent::IsLocalDriveFilePath(L"C:\\test.txt"));
    EXPECT_FALSE(recent::IsLocalDriveFilePath(L"\\\\server\\share\\file.txt"));
    EXPECT_FALSE(recent::IsLocalDriveFilePath(L"relative\\file.txt"));
}

TEST_F(SidebarModelTest, SearchMatchesIgnoringCaseAndWidth)
{
    EXPECT_TRUE(MatchesQuery(L"Quarterly Report.pdf", L""));
    EXPECT_TRUE(MatchesQuery(L"Quarterly Report.pdf", L"report"));
    EXPECT_TRUE(MatchesQuery(L"Ｒｅｐｏｒｔ", L"report"));
    EXPECT_TRUE(MatchesQuery(L"季度合同.docx", L"合同"));
    EXPECT_FALSE(MatchesQuery(L"Quarterly Report.pdf", L"invoice"));
    EXPECT_FALSE(MatchesQuery(L"", L"a"));
}

TEST_F(SidebarModelTest, ShelfGridAndActions)
{
    EXPECT_FLOAT_EQ(ShelfContentHeight(0), 0.f);
    EXPECT_FLOAT_EQ(ShelfContentHeight(4), kShelfTileH);
    EXPECT_FLOAT_EQ(ShelfContentHeight(5), 2.f * kShelfTileH + kShelfTileGap);
    const D2D1_RECT_F last = ShelfTileRect(3, 16.f, 0.f);
    EXPECT_FLOAT_EQ(last.right, 16.f + kContentWidth); // four tiles fill the content width
    const D2D1_RECT_F next = ShelfTileRect(4, 16.f, 0.f);
    EXPECT_FLOAT_EQ(next.left, 16.f);
    EXPECT_FLOAT_EQ(next.top, kShelfTileH + kShelfTileGap);

    const D2D1_RECT_F a0 = ActionRect(300.f, 50.f, 0), a1 = ActionRect(300.f, 50.f, 1);
    EXPECT_FLOAT_EQ(a0.right, 300.f);
    EXPECT_FLOAT_EQ(a1.right, a0.left - kActionGap);
    EXPECT_FLOAT_EQ((a0.top + a0.bottom) * 0.5f, 50.f);
}

TEST_F(SidebarModelTest, ConfirmingHeaderGrowsAndBodiesShrink)
{
    SectionConfig cfg;
    const Layout plain = ComputeLayout(cfg, 0.f, 0.f, kContentWidth, 600.f);
    cfg.headerExtra[1] = kConfirmNoteH;
    const Layout confirming = ComputeLayout(cfg, 0.f, 0.f, kContentWidth, 600.f);
    EXPECT_FLOAT_EQ(confirming.sections[1].header.bottom - confirming.sections[1].header.top, kHeaderH + kConfirmNoteH);
    EXPECT_FLOAT_EQ(confirming.sections[1].body.top, confirming.sections[1].header.bottom);
    EXPECT_NEAR(confirming.sections[2].body.bottom, plain.sections[2].body.bottom, 0.01f);
}

} // namespace
} // namespace atrium
