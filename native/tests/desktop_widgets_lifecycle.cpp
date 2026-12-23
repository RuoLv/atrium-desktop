#include "settings.h"
#include "shell/desktop_shelf.h"
#include "shell/media_session.h"
#include "ui/desktop_widgets.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>

namespace atrium {

struct DesktopWidgetsTestAccess {
    static bool Enabled(const DesktopWidgets& dw) { return dw.enabled_; }
    static size_t WidgetCount(const DesktopWidgets& dw) { return dw.widgets_.size(); }
    static bool HasMediaWatcher(const DesktopWidgets& dw) { return dw.media_ != nullptr; }
    static bool HasShelf(const DesktopWidgets& dw) { return dw.shelf_ != nullptr; }
    static bool SamplesGpu(const DesktopWidgets& dw) { return dw.gpuThread_.joinable(); }
    static bool SamplesNetwork(const DesktopWidgets& dw) { return dw.network_->Active(); }
    static void RemoveLast(DesktopWidgets& dw) { dw.RemoveNow(*dw.widgets_.back()); }
    static bool HasHooks(const DesktopWidgets& dw) { return dw.hook_ || dw.minHook_ || dw.showHook_ || dw.uncloakHook_; }
    static HWND Host(const DesktopWidgets& dw) { return dw.host_; }
};

namespace {

void PumpBriefStaMessages(DWORD ms)
{
    const ULONGLONG deadline = GetTickCount64() + ms;
    for (;;) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        const ULONGLONG now = GetTickCount64();
        if (now >= deadline)
            break;
        MsgWaitForMultipleObjects(0, nullptr, FALSE, static_cast<DWORD>(std::min<ULONGLONG>(20, deadline - now)), QS_ALLINPUT);
    }
}

} // namespace

TEST(DesktopWidgetsLifecycleTest, SetEnabledFalseStopsSourcesAndDestroysCleanly)
{
    const std::wstring dir = DataDirectory();
    if (dir.find(L"desktop_widgets_lifecycle") == std::wstring::npos)
        GTEST_SKIP() << "Requires isolated --development --data-dir desktop_widgets_lifecycle";

    const std::filesystem::path widgetsPath = std::filesystem::path(dir) / L"widgets.json";
    {
        std::ofstream f(widgetsPath, std::ios::binary | std::ios::trunc);
        f << R"({"widgets":[{"kind":"music","size":"medium","col":0,"row":0},{"kind":"deskfiles","size":"large","col":2,"row":0}]})";
        ASSERT_TRUE(f.good());
    }

    DesktopWidgets widgets(GetModuleHandleW(nullptr));
    ASSERT_NE(DesktopWidgetsTestAccess::Host(widgets), nullptr);

    const RECT work{0, 0, 1920, 1080};
    const std::vector<WidgetDisplay> screens{{L"main", nullptr, work, work, true}, {L"other", nullptr, work, work, false}};
    widgets.SetDisplays(screens, L"main", false);
    widgets.SetEnabled(true);
    PumpBriefStaMessages(120);
    EXPECT_TRUE(DesktopWidgetsTestAccess::Enabled(widgets));
    EXPECT_EQ(DesktopWidgetsTestAccess::WidgetCount(widgets), 2u);
    EXPECT_TRUE(DesktopWidgetsTestAccess::HasMediaWatcher(widgets));
    EXPECT_TRUE(DesktopWidgetsTestAccess::HasShelf(widgets));
    EXPECT_TRUE(DesktopWidgetsTestAccess::HasHooks(widgets));

    // No timer messages between these changes. Sources should follow the visible widgets immediately.
    ASSERT_TRUE(widgets.Add(WidgetKind::Network, WidgetSize::Medium));
    EXPECT_TRUE(DesktopWidgetsTestAccess::SamplesNetwork(widgets));
    widgets.SetDisplays(screens, L"other", false);
    EXPECT_FALSE(DesktopWidgetsTestAccess::SamplesNetwork(widgets));
    EXPECT_FALSE(DesktopWidgetsTestAccess::HasMediaWatcher(widgets));
    widgets.SetDisplays(screens, L"main", false);
    EXPECT_TRUE(DesktopWidgetsTestAccess::SamplesNetwork(widgets));
    EXPECT_TRUE(DesktopWidgetsTestAccess::HasMediaWatcher(widgets));
    DesktopWidgetsTestAccess::RemoveLast(widgets);
    EXPECT_FALSE(DesktopWidgetsTestAccess::SamplesNetwork(widgets));

    // A GPU tile borrows the menu bar's sampler and resumes its own when the menu entry is removed.
    widgets.SetMenuGpu(true);
    ASSERT_TRUE(widgets.Add(WidgetKind::System, WidgetSize::Medium, {}, LR"({"metrics":["gpu"]})"));
    EXPECT_FALSE(DesktopWidgetsTestAccess::SamplesGpu(widgets));
    widgets.SetMenuGpu(false);
    EXPECT_TRUE(DesktopWidgetsTestAccess::SamplesGpu(widgets));
    widgets.SetMenuGpu(true);
    EXPECT_FALSE(DesktopWidgetsTestAccess::SamplesGpu(widgets));

    // Add through the gallery's JSON path on another display. Editing by id must only affect that tile.
    widgets.SetDisplays(screens, L"main", true);
    ASSERT_TRUE(widgets.Add(WidgetKind::System, WidgetSize::Medium, {}, LR"({"display":"other","metrics":["cpu"]})"));
    WidgetLayoutData before;
    ASSERT_TRUE(ParseWidgetLayoutJson(ReadTextFile(widgetsPath.wstring()), L"main", before));
    ASSERT_FALSE(before.widgets.empty());
    const auto& added = before.widgets.back();
    ASSERT_EQ(added.display, L"other");
    ASSERT_FALSE(added.content.id.empty());
    const auto edit = LR"({"id":")" + added.content.id + LR"(","metrics":["memory"]})";
    ASSERT_TRUE(widgets.SetOptions(edit));
    WidgetLayoutData after;
    ASSERT_TRUE(ParseWidgetLayoutJson(ReadTextFile(widgetsPath.wstring()), L"main", after));
    ASSERT_EQ(after.widgets.size(), before.widgets.size());
    for (size_t i = 0; i < after.widgets.size(); ++i) {
        const auto& tile = after.widgets[i];
        EXPECT_EQ(tile.display, before.widgets[i].display);
        EXPECT_EQ(tile.content.id, before.widgets[i].content.id);
        if (tile.content.id == added.content.id)
            EXPECT_EQ(tile.content.metrics, std::vector<std::wstring>{L"memory"});
        else
            EXPECT_EQ(tile.content.metrics, before.widgets[i].content.metrics);
    }

    widgets.SetEnabled(false);
    EXPECT_FALSE(DesktopWidgetsTestAccess::Enabled(widgets));
    EXPECT_EQ(DesktopWidgetsTestAccess::WidgetCount(widgets), 0u);
    EXPECT_FALSE(DesktopWidgetsTestAccess::HasMediaWatcher(widgets));
    EXPECT_FALSE(DesktopWidgetsTestAccess::HasHooks(widgets));
    // Calling SetEnabled(false) a second time must remain an idempotent no-op.
    widgets.SetEnabled(false);
    PumpBriefStaMessages(40);
}

} // namespace atrium
