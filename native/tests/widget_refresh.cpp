#include "ui/widget_faces.h"
#include "ui/widget_refresh_policy.h"

#include <gtest/gtest.h>

using atrium::RefitWidgetGrid;
using atrium::ShouldSampleDisk;
using atrium::WidgetGridSlot;
using atrium::WidgetKind;
using atrium::WidgetLocationConfig;
using atrium::WidgetNeedsForecast;
using atrium::WidgetNeedsMinuteRefresh;
using atrium::WidgetSize;

namespace {

TEST(WidgetRefreshTest, MinuteRefreshPolicy)
{
    struct Case {
        WidgetKind kind;
        bool expected;
        const char* name;
    };
    const Case cases[] = {
        {WidgetKind::Clock, true, "Clock needs minute refresh"},
        {WidgetKind::Digital, true, "Digital needs minute refresh"},
        {WidgetKind::WeatherCalendar, true, "The combined calendar rolls over at midnight"},
        {WidgetKind::Calendar, true, "Calendar needs minute refresh"},
        {WidgetKind::Battery, false, "Battery does not need minute refresh"},
        {WidgetKind::System, false, "System does not need minute refresh"},
        {WidgetKind::Notes, false, "Notes does not need minute refresh"},
        {WidgetKind::Reminders, false, "Reminders does not need minute refresh"},
        {WidgetKind::Photos, false, "Photos does not need minute refresh"},
        {WidgetKind::Weather, false, "Weather does not need minute refresh"},
        {WidgetKind::Bluetooth, false, "Bluetooth does not need minute refresh"},
        {WidgetKind::Network, false, "Network does not need minute refresh"},
    };
    for (const Case& c : cases)
        EXPECT_EQ(WidgetNeedsMinuteRefresh(c.kind), c.expected) << c.name;
}

TEST(WidgetRefreshTest, ClockNeedsForecastOnlyToResolveMissingTimeZone)
{
    WidgetLocationConfig place;
    EXPECT_FALSE(WidgetNeedsForecast(WidgetKind::Clock, place));
    place.manual = true;
    EXPECT_TRUE(WidgetNeedsForecast(WidgetKind::Digital, place));
    place.timezone = L"Tokyo Standard Time";
    EXPECT_FALSE(WidgetNeedsForecast(WidgetKind::Digital, place));
    EXPECT_TRUE(WidgetNeedsForecast(WidgetKind::Weather, place));
    EXPECT_TRUE(WidgetNeedsForecast(WidgetKind::WeatherCalendar, place));
}

TEST(WidgetRefreshTest, DiskSamplingCadence)
{
    EXPECT_TRUE(ShouldSampleDisk(false, 0, 0)) << "unsampled disk samples immediately at t=0";
    EXPECT_FALSE(ShouldSampleDisk(true, 2000, 0)) << "disk is not re-sampled at t=2000ms";
    EXPECT_FALSE(ShouldSampleDisk(true, 29999, 0)) << "disk is not re-sampled at t=29999ms";
    EXPECT_TRUE(ShouldSampleDisk(true, 30000, 0)) << "disk re-samples at t=30000ms";
    EXPECT_FALSE(ShouldSampleDisk(true, 30999, 1000)) << "disk respects non-zero baseline before 30000ms";
    EXPECT_TRUE(ShouldSampleDisk(true, 31000, 1000)) << "disk re-samples from non-zero baseline at 30000ms";
}

TEST(WidgetRefreshTest, RefitWidgetGridShrinkOverflowAndRestore)
{
    // Simulate unplugging HDMI (9 cols x 5 rows -> 7 cols x 4 rows), then replugging back to 9 cols x 5 rows.
    std::vector<WidgetGridSlot> slots{
        {WidgetSize::Medium, 7, 0, 7, 0, false}, // was at col 7..8 on 100% external monitor
        {WidgetSize::Small, 0, 0, 0, 0, false},
        {WidgetSize::Large, 7, 2, 7, 2, false},  // was at col 7..8, row 2..3
    };
    RefitWidgetGrid(slots, 7, 4);
    for (const auto& s : slots) {
        ASSERT_FALSE(s.overflowHidden) << "all three fit within 7x4 laptop grid";
        EXPECT_GE(s.col, 0);
        EXPECT_LE(s.col + atrium::WidgetCols(s.size), 7);
        EXPECT_GE(s.row, 0);
        EXPECT_LE(s.row + atrium::WidgetRows(s.size), 4);
    }
    EXPECT_EQ(slots[0].savedCol, 7) << "savedCol preserves external-monitor position";
    EXPECT_EQ(slots[2].savedCol, 7) << "savedCol preserves external-monitor position";

    // Shrink to 2x1: valid saved widget at (0,0) keeps its cell while overflowing widgets hide.
    RefitWidgetGrid(slots, 2, 1);
    EXPECT_TRUE(slots[0].overflowHidden);
    EXPECT_FALSE(slots[1].overflowHidden);
    EXPECT_EQ(slots[1].col, 0);
    EXPECT_EQ(slots[1].row, 0);
    EXPECT_TRUE(slots[2].overflowHidden);
    EXPECT_EQ(slots[2].savedCol, 7);
    EXPECT_EQ(slots[2].savedRow, 2);

    // Overflowing widget 0 cannot evict a later widget whose saved (0,0) cell fits.
    std::vector<WidgetGridSlot> twoPass{
        {WidgetSize::Small, 6, 0, 6, 0, false},
        {WidgetSize::Small, 0, 0, 0, 0, false},
    };
    RefitWidgetGrid(twoPass, 2, 1);
    EXPECT_FALSE(twoPass[0].overflowHidden);
    EXPECT_FALSE(twoPass[1].overflowHidden);
    EXPECT_EQ(twoPass[1].col, 0) << "pass 1 reserves valid saved slot for later widget";
    EXPECT_EQ(twoPass[1].row, 0);
    EXPECT_EQ(twoPass[0].col, 1) << "pass 2 moves overflowing widget into remaining free cell";
    EXPECT_EQ(twoPass[0].row, 0);

    // Plug HDMI back in (9x5): every widget snaps back to its exact saved cell.
    RefitWidgetGrid(slots, 9, 5);
    EXPECT_FALSE(slots[0].overflowHidden);
    EXPECT_FALSE(slots[1].overflowHidden);
    EXPECT_FALSE(slots[2].overflowHidden);
    EXPECT_EQ(slots[0].col, 7);
    EXPECT_EQ(slots[0].row, 0);
    EXPECT_EQ(slots[2].col, 7);
    EXPECT_EQ(slots[2].row, 2);
}

} // namespace
