#include "ui/spotlight_layout.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

using namespace atrium;
using namespace atrium::spotlight;

namespace {

Row HeaderRow(std::wstring text) { return {true, std::move(text), {}, -1, 0}; }
Row ItemRow(int resultIndex) { return {false, {}, {}, resultIndex, 0}; }

TEST(SpotlightLayoutTest, RowTopsAndContentHeight)
{
    const std::vector<Row> rows = {
        HeaderRow(L"Top Hit"), ItemRow(0), HeaderRow(L"Applications"), ItemRow(1), ItemRow(2),
    };
    const ContentLayout c = MeasureContent(rows, true, kMaxList);
    ASSERT_EQ(c.rowTops.size(), rows.size());
    EXPECT_FLOAT_EQ(c.rowTops[0], 0.f);
    EXPECT_FLOAT_EQ(c.rowTops[1], kHeaderH);
    EXPECT_FLOAT_EQ(c.rowTops[2], kHeaderH + kRowH);
    EXPECT_FLOAT_EQ(c.rowTops[3], 2.f * kHeaderH + kRowH);
    EXPECT_FLOAT_EQ(c.rowTops[4], 2.f * kHeaderH + 2.f * kRowH);
    EXPECT_FLOAT_EQ(c.contentH, 2.f * kHeaderH + 3.f * kRowH);
}

TEST(SpotlightLayoutTest, TargetHeightWithAndWithoutFooter)
{
    const ContentLayout empty = MeasureContent({}, false, kMaxList);
    EXPECT_TRUE(empty.rowTops.empty());
    EXPECT_FLOAT_EQ(empty.contentH, 0.f);
    EXPECT_FLOAT_EQ(empty.targetH, kFieldH);
    EXPECT_FLOAT_EQ(empty.viewH, 0.f);
    EXPECT_FLOAT_EQ(empty.maxScroll, 0.f);
    EXPECT_FALSE(empty.footer);

    // Header-only status row (e.g. "Searching WSL…"): no footer.
    const std::vector<Row> statusOnly = {HeaderRow(L"Searching WSL…")};
    const ContentLayout noFooter = MeasureContent(statusOnly, false, kMaxList);
    EXPECT_FALSE(noFooter.footer);
    EXPECT_FLOAT_EQ(noFooter.contentH, kHeaderH);
    EXPECT_FLOAT_EQ(noFooter.targetH, kFieldH + 2.f * kListPad + kHeaderH);
    EXPECT_FLOAT_EQ(noFooter.viewH, kHeaderH);
    EXPECT_FLOAT_EQ(noFooter.maxScroll, 0.f);

    // Normal rows with results: includes footer height.
    const std::vector<Row> withResults = {HeaderRow(L"Documents"), ItemRow(0), ItemRow(1)};
    const ContentLayout withFooter = MeasureContent(withResults, true, kMaxList);
    const float expectedContent = kHeaderH + 2.f * kRowH;
    EXPECT_TRUE(withFooter.footer);
    EXPECT_FLOAT_EQ(withFooter.targetH, kFieldH + 2.f * kListPad + expectedContent + kFooterH);
}

TEST(SpotlightLayoutTest, ViewHeightAndMaxScroll)
{
    std::vector<Row> rows;
    rows.push_back(HeaderRow(L"Documents"));
    for (int i = 0; i < 20; ++i)
        rows.push_back(ItemRow(i));
    const float expectedContent = kHeaderH + 20.f * kRowH;

    // Fits inside maxListH -> no scroll.
    const ContentLayout fits = MeasureContent(rows, true, expectedContent + 100.f);
    EXPECT_FLOAT_EQ(fits.viewH, expectedContent);
    EXPECT_FLOAT_EQ(fits.maxScroll, 0.f);

    // Exceeds maxListH -> viewH capped, maxScroll = contentH - viewH.
    const float cap = 300.f;
    const ContentLayout overflows = MeasureContent(rows, true, cap);
    EXPECT_FLOAT_EQ(overflows.viewH, cap);
    EXPECT_FLOAT_EQ(overflows.maxScroll, expectedContent - cap);
    EXPECT_FLOAT_EQ(overflows.targetH, kFieldH + 2.f * kListPad + cap + kFooterH);
}

TEST(SpotlightLayoutTest, FrameFollowsShownHeightAndPlateRight)
{
    std::vector<Row> manyRows = {HeaderRow(L"Documents")};
    for (int i = 0; i < 20; ++i)
        manyRows.push_back(ItemRow(i));
    const ContentLayout scrollable = MeasureContent(manyRows, true, 300.f);
    ASSERT_GT(scrollable.maxScroll, 1.f);

    // Mid-animation shownH below targetH: listBottom follows shownH and stays >= listTop.
    const float midShown = 220.f;
    const FrameLayout mid = Frame(scrollable, kW, midShown);
    EXPECT_FLOAT_EQ(mid.listTop, kFieldH + kListPad);
    EXPECT_FLOAT_EQ(mid.listBottom, midShown - kFooterH - kListPad);
    EXPECT_FLOAT_EQ(mid.footerTop, midShown - kFooterH);
    EXPECT_FLOAT_EQ(mid.plateRight, kW - 16.f);

    // Very small shownH clamps listBottom to listTop and footerTop to kFieldH.
    const FrameLayout collapsed = Frame(scrollable, kW, kFieldH);
    EXPECT_FLOAT_EQ(collapsed.listBottom, collapsed.listTop);
    EXPECT_FLOAT_EQ(collapsed.footerTop, kFieldH);

    // Non-scrollable content uses kRowInset on the right; no-footer frame sets footerTop = shownH.
    const std::vector<Row> headerOnlyRows = {HeaderRow(L"Searching WSL…")};
    const ContentLayout headerOnly = MeasureContent(headerOnlyRows, false, kMaxList);
    const FrameLayout noFooterFrame = Frame(headerOnly, kW, headerOnly.targetH);
    EXPECT_FLOAT_EQ(noFooterFrame.listBottom, headerOnly.targetH - kListPad);
    EXPECT_FLOAT_EQ(noFooterFrame.footerTop, headerOnly.targetH);
    EXPECT_FLOAT_EQ(noFooterFrame.plateRight, kW - kRowInset);
}

TEST(SpotlightLayoutTest, RealResultsFilesScopeLayoutMatchesManualCalculation)
{
    std::vector<filesearch::Result> found;
    found.reserve(30);
    for (int i = 0; i < 30; ++i)
        found.push_back({L"C:\\work\\doc_" + std::to_wstring(i) + L".txt", false, 0, {}});

    Results model;
    model.SetQuery(L"doc", Scope::Files, {}, {});
    model.SetFiles(std::move(found), 30, [](const std::wstring& f) { return f; }, {});

    // 1 "Documents" header + 30 document rows + 1 "Search in File Explorer" row.
    const auto& rows = model.Rows();
    ASSERT_EQ(rows.size(), 32u);
    ASSERT_FALSE(model.Empty());

    const float cap = 400.f;
    const ContentLayout c = MeasureContent(rows, !model.Empty(), cap);
    const float expectedContentH = kHeaderH + 31.f * kRowH;
    EXPECT_TRUE(c.footer);
    EXPECT_FLOAT_EQ(c.contentH, expectedContentH);
    EXPECT_FLOAT_EQ(c.viewH, cap);
    EXPECT_FLOAT_EQ(c.maxScroll, expectedContentH - cap);
    EXPECT_FLOAT_EQ(c.targetH, kFieldH + 2.f * kListPad + cap + kFooterH);
    ASSERT_EQ(c.rowTops.size(), 32u);
    EXPECT_FLOAT_EQ(c.rowTops[0], 0.f);
    EXPECT_FLOAT_EQ(c.rowTops[1], kHeaderH);
    EXPECT_FLOAT_EQ(c.rowTops[31], kHeaderH + 30.f * kRowH);

    const FrameLayout settled = Frame(c, kW, c.targetH);
    EXPECT_FLOAT_EQ(settled.listTop, kFieldH + kListPad);
    EXPECT_FLOAT_EQ(settled.listBottom, kFieldH + kListPad + cap);
    EXPECT_FLOAT_EQ(settled.footerTop, c.targetH - kFooterH);
    EXPECT_FLOAT_EQ(settled.plateRight, kW - 16.f);
}

TEST(SpotlightLayoutTest, FilterRowOffsetsTargetViewAndFrame)
{
    // Empty rows still expand targetH by kFilterH so the filter chips stay visible.
    const ContentLayout emptyWithFilter = MeasureContent({}, false, kMaxList, kFilterH);
    EXPECT_FLOAT_EQ(emptyWithFilter.filterH, kFilterH);
    EXPECT_FLOAT_EQ(emptyWithFilter.targetH, kFieldH + kFilterH);
    EXPECT_FLOAT_EQ(emptyWithFilter.viewH, 0.f);
    EXPECT_FLOAT_EQ(emptyWithFilter.maxScroll, 0.f);

    // Non-empty rows offset targetH and Frame::listTop/footerTop by filterH without shrinking viewH.
    std::vector<Row> rows = {HeaderRow(L"Documents")};
    for (int i = 0; i < 20; ++i)
        rows.push_back(ItemRow(i));
    const float cap = 300.f;
    const ContentLayout withFilter = MeasureContent(rows, true, cap, kFilterH);
    const float expectedContent = kHeaderH + 20.f * kRowH;
    EXPECT_FLOAT_EQ(withFilter.filterH, kFilterH);
    EXPECT_FLOAT_EQ(withFilter.viewH, cap);
    EXPECT_FLOAT_EQ(withFilter.maxScroll, expectedContent - cap);
    EXPECT_FLOAT_EQ(withFilter.targetH, kFieldH + kFilterH + 2.f * kListPad + cap + kFooterH);

    const FrameLayout settled = Frame(withFilter, kW, withFilter.targetH);
    EXPECT_FLOAT_EQ(settled.listTop, kFieldH + kFilterH + kListPad);
    EXPECT_FLOAT_EQ(settled.listBottom, kFieldH + kFilterH + kListPad + cap);
    EXPECT_FLOAT_EQ(settled.footerTop, withFilter.targetH - kFooterH);

    // Small shownH clamps footerTop to kFieldH + kFilterH.
    const FrameLayout collapsed = Frame(withFilter, kW, kFieldH + kFilterH);
    EXPECT_FLOAT_EQ(collapsed.listBottom, collapsed.listTop);
    EXPECT_FLOAT_EQ(collapsed.footerTop, kFieldH + kFilterH);
}

} // namespace
