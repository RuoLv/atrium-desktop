// Exercise the real window, input handling and worker messages against an isolated history.
#include "posted.h"
#include "settings.h"
#include "shell/clipboard_store.h"
#include "test_png.h"
#include "ui/sidebar.h"

#include <gtest/gtest.h>
#include <winrt/base.h>
#include <psapi.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>

namespace atrium {
namespace {

class TestSource final : public clipboard::Source {
public:
    void RequestRefresh(float) override {}
    void Remove(std::wstring) override {}
    void Clear() override {}
    void Activate(std::wstring id) override { activated = std::move(id); }
    clipboard::Content Fetch(const std::wstring& id) override
    {
        fetched = id;
        return {text, {}};
    }
    std::wstring activated, fetched, text;
};

class SidebarInteraction : public testing::Test {
protected:
    void SetUp() override
    {
        ASSERT_TRUE(SUCCEEDED(OleInitialize(nullptr)));
        initialized_ = true;
        ASSERT_FALSE(DataDirectoryArgs().empty());
        ASSERT_EQ(std::filesystem::path(DataDirectory()).filename(), L"sidebar_interaction");
    }
    void TearDown() override
    {
        if (initialized_)
            OleUninitialize();
    }

private:
    bool initialized_ = false;
};

} // namespace

struct SidebarTestAccess {
    Sidebar bar{GetModuleHandleW(nullptr)};
    HWND window = bar.surface_.Hwnd();
    int iconReplies = 0;

    template<class Predicate> bool WaitFor(Predicate done)
    {
        const auto deadline = GetTickCount64() + 8000;
        while (!done()) {
            if (GetTickCount64() >= deadline)
                return false;
            MSG msg{};
            if (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                // Ignore global mouse clicks on the user's desktop while pumping the offscreen window.
                if (msg.hwnd == window && msg.message == Sidebar::kOutsideClickMsg)
                    continue;
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
                if (msg.hwnd == window && msg.message == Sidebar::kIconReadyMsg)
                    ++iconReplies;
            } else {
                MsgWaitForMultipleObjects(0, nullptr, FALSE, 10, QS_ALLINPUT);
            }
        }
        return true;
    }

    void Open()
    {
        Sidebar::Options options;
        options.enabled = true;
        options.sections = {true, false, true};
        options.atriumClipboard = true;
        options.clipboardPaused = true;
        bar.Configure(options);
        bar.Open({12000, 100, 13000, 1550}, nullptr, Sidebar::RevealMode::Edge);
        KillTimer(window, Sidebar::kLeaveCheckTimer);
        KillTimer(window, Sidebar::kEdgePollTimer);
    }

    void Send(UINT message, float x, float y, WPARAM keys = 0) const
    {
        const float s = bar.surface_.Scale();
        POINT pt = bar.surface_.ContentToScreen({std::lround(x * s), std::lround(y * s)});
        ScreenToClient(window, &pt);
        SendMessageW(window, message, keys, MAKELPARAM(pt.x, pt.y));
    }

    void ClickAction(int section, size_t slot) const
    {
        float right = 0, y = 0;
        bar.ActionAnchor({section, 0}, right, y);
        const auto rect = sidebar::ActionRect(right, y, slot);
        const float x = (rect.left + rect.right) / 2;
        Send(WM_MOUSEMOVE, x, y);
        Send(WM_LBUTTONDOWN, x, y, MK_LBUTTON);
        Send(WM_LBUTTONUP, x, y);
    }

    void CheckActions()
    {
        bar.shelf_.Clear();
        auto fake = std::make_unique<TestSource>();
        auto& source = *fake;
        bar.clipboard_ = std::move(fake);
        bar.options_.atriumClipboard = true;
        Open();
        auto snapshot = std::make_unique<clipboard::Snapshot>();
        for (const auto* id : {L"first", L"second"}) {
            auto& item = snapshot->items.emplace_back();
            item.id = item.text = id;
            item.kind = clipboard::ItemKind::Text;
        }
        ASSERT_TRUE(PostOwned(window, Sidebar::kClipboardReadyMsg, 0, std::move(snapshot)));
        ASSERT_TRUE(WaitFor([&] { return bar.clipCards_.size() == 2 && bar.animValue_ >= 0.999f; }));
        const auto second = bar.ItemRect({0, 1});
        const float x = second.left + 30, y = second.top + 20;
        Send(WM_LBUTTONDOWN, x, y, MK_LBUTTON);
        Send(WM_MOUSEMOVE, x + 1, y, MK_LBUTTON);
        ASSERT_EQ(bar.press_.index, 1);
        Send(WM_LBUTTONUP, x + 1, y);
        EXPECT_EQ(source.activated, L"second");
        source.activated.clear();
        Send(WM_LBUTTONDOWN, x, y, MK_LBUTTON);
        // Fetch returns empty so the gesture stops before entering the system drag loop.
        Send(WM_MOUSEMOVE, x + static_cast<float>(GetSystemMetrics(SM_CXDRAG)) + 8, y, MK_LBUTTON);
        Send(WM_LBUTTONUP, x, y);
        EXPECT_EQ(source.fetched, L"second");
        EXPECT_TRUE(source.activated.empty());
        EXPECT_FALSE(bar.press_.Item());

        Send(WM_LBUTTONDOWN, x, y, MK_LBUTTON);
        ASSERT_EQ(bar.press_.index, 1);
        auto changed = std::make_unique<clipboard::Snapshot>(bar.clipSnap_);
        changed->items.pop_back();
        ASSERT_TRUE(PostOwned(window, Sidebar::kClipboardReadyMsg, 0, std::move(changed)));
        ASSERT_TRUE(WaitFor([&] { return bar.clipCards_.size() == 1; }));
        Send(WM_LBUTTONUP, x, y);
        EXPECT_TRUE(source.activated.empty());

        CheckShelf(source);
    }

    void CheckShelf(TestSource& source)
    {
        source.text = L"Shelf regression";
        ClickAction(0, 1);
        ASSERT_EQ(bar.shelf_.Items().size(), 1u);
        const auto path = bar.shelf_.Items().front().path;
        // Shell icon extraction can temporarily hold the new file without delete sharing.
        // Let it finish before the editor replaces the file or the test removes it.
        ASSERT_TRUE(WaitFor([&] { return iconReplies == 1; }));
        ASSERT_EQ(ReadTextFile(path), source.text);
        ASSERT_TRUE(WriteTextFile(path, L"edited")) << GetLastError();
        ClickAction(2, 0);
        EXPECT_TRUE(bar.shelf_.Items().empty());
        EXPECT_EQ(ReadTextFile(path), L"edited");
        ClickAction(0, 1);
        ASSERT_EQ(bar.shelf_.Items().size(), 1u);
        const auto other = bar.shelf_.Items().front().path;
        ASSERT_NE(other, path);
        ASSERT_TRUE(WaitFor([&] { return iconReplies == 2; }));
        bar.OnHeaderAction(sidebar::Section::Shelf);
        ASSERT_FALSE(bar.shelf_.Items().empty());
        bar.confirmAtMs_ -= GetDoubleClickTime();
        bar.OnHeaderAction(sidebar::Section::Shelf);
        shelf::Store saved;
        saved.Load();
        EXPECT_TRUE(saved.Items().empty());
        EXPECT_EQ(ReadTextFile(other), source.text);
        EXPECT_EQ(ReadTextFile(path), L"edited");
        std::filesystem::remove(path);
        std::filesystem::remove(other);
    }

    void CheckThumbnails()
    {
        constexpr size_t kCount = clipboard::kMaxThumbnailCache + 12;
        clipboard::ClipboardDiskStore store(DataDirectory() + L"\\clipboard");
        ASSERT_TRUE(store.Load(200));
        store.Clear();
        winrt::com_ptr<IWICImagingFactory> wic;
        ASSERT_TRUE(SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.put()))));
        const auto now = sidebar::NowFileTime();
        for (size_t i = 0; i < kCount; ++i) {
            std::wstring id;
            bool duplicate = false;
            std::vector<std::wstring> trimmed;
            ASSERT_TRUE(
                store.AddPng(test::MakePng(wic.get(), 96, 96, static_cast<uint8_t>(i)), 96, 96, now + static_cast<int64_t>(i), 200, id, duplicate, trimmed));
            ASSERT_FALSE(duplicate);
        }
        Open();
        auto loaded = [&](size_t i) { return !bar.clipSnap_.items[i].image.Empty(); };
        ASSERT_TRUE(WaitFor([&] { return bar.clipCards_.size() == kCount && loaded(0) && bar.animValue_ >= 0.999f; }));
        ASSERT_FALSE(loaded(kCount - 1));
        // Sweep by card offsets to force eviction, independent of the runner's DPI and wheel settings.
        for (size_t i = 1; i < kCount; ++i) {
            bar.scroll_[0] = bar.scrollTarget_[0] = std::min(bar.MaxScroll(0), bar.clipCards_[i].y);
            bar.surface_.Invalidate();
            ASSERT_TRUE(WaitFor([&] { return loaded(i); }))
                << i << " visible=" << bar.Visible() << " scroll=" << bar.scroll_[0] << " top=" << bar.clipCards_[i].y << " max=" << bar.MaxScroll(0)
                << " pending=" << bar.pendingThumbnails_.size() << " scale=" << bar.surface_.Scale();
        }
        ASSERT_FALSE(loaded(0));
        bar.scroll_[0] = bar.scrollTarget_[0] = 0;
        bar.surface_.Invalidate();
        ASSERT_TRUE(WaitFor([&] { return loaded(0); }));
    }

    void CheckQueuedWork()
    {
        bar.clipboard_ = std::make_unique<TestSource>();
        auto image = IconImage(1, 1, {1, 2, 3, 255});
        auto snapshot = std::make_unique<clipboard::Snapshot>();
        snapshot->items.emplace_back().image = image;
        ASSERT_TRUE(PostOwned(window, Sidebar::kClipboardReadyMsg, 0, std::move(snapshot)));
        ASSERT_TRUE(PostMessageW(window, Sidebar::kClipboardPasteMsg, 1, 0));
        bar.Configure({});
        EXPECT_EQ(image.pixels.use_count(), 1);
        MSG msg{};
        EXPECT_FALSE(PeekMessageW(&msg, window, Sidebar::kClipboardPasteMsg, Sidebar::kClipboardPasteMsg, PM_NOREMOVE));

        bar.ShelfChanged();
        const auto old = bar.shelfSize_.request;
        bar.ShelfChanged();
        ASSERT_NE(bar.shelfSize_.request, old);
        ASSERT_TRUE(WaitFor([&] { return bar.shelfSize_.known; }));
        const auto bytes = bar.shelfSize_.bytes;
        ASSERT_TRUE(PostOwned(window, Sidebar::kShelfSizeMsg, 0, std::make_unique<file_sizes::SizeResult>(file_sizes::SizeResult{old, bytes + 1, false})));
        ASSERT_TRUE(WaitFor([&] { return !PeekMessageW(&msg, window, Sidebar::kShelfSizeMsg, Sidebar::kShelfSizeMsg, PM_NOREMOVE); }));
        EXPECT_EQ(bar.shelfSize_.bytes, bytes);
    }

    void CheckReopen()
    {
        // Only the lifecycle assertions gate CI. WARP timings and process counters
        // include scheduling and cache growth and are useful on a fixed host.
        using Clock = std::chrono::steady_clock;
        std::vector<double> intervals, paints;
        auto last = Clock::time_point{};
        const auto owner = GetWindowThreadProcessId(window, nullptr);
        bar.surface_.paint = [&](Canvas& canvas) {
            EXPECT_EQ(GetCurrentThreadId(), owner);
            const auto start = Clock::now();
            if (last != Clock::time_point{})
                intervals.push_back(std::chrono::duration<double, std::milli>(start - last).count());
            last = start;
            bar.Paint(canvas);
            paints.push_back(std::chrono::duration<double, std::milli>(Clock::now() - start).count());
        };
        bar.clipboard_ = std::make_unique<TestSource>();
        bar.options_.atriumClipboard = true;
        for (int i = 0; i < 40; ++i) {
            auto& item = bar.clipSnap_.items.emplace_back();
            item.id = std::to_wstring(i);
            item.kind = clipboard::ItemKind::Text;
            item.text = L"Clipboard item " + item.id;
        }
        for (int cycle = 0; cycle <= 5; ++cycle) {
            last = {};
            Open();
            ASSERT_TRUE(WaitFor([&] { return bar.animValue_ >= 0.999f; }));
            ASSERT_TRUE(bar.Visible());
            bar.Close();
            ASSERT_TRUE(WaitFor([&] { return !bar.surface_.Visible(); }));
            EXPECT_EQ(bar.mouseWatcherToken_, 0);
            EXPECT_NE(GetCapture(), window);
            if (cycle == 0) {
                intervals.clear();
                paints.clear();
            }
            if (cycle == 0 || cycle == 5) {
                DWORD handles = 0;
                PROCESS_MEMORY_COUNTERS_EX memory{};
                ASSERT_TRUE(GetProcessHandleCount(GetCurrentProcess(), &handles));
                ASSERT_TRUE(GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory), sizeof(memory)));
                std::printf("Sidebar cycle=%d handles=%lu gdi=%lu user=%lu private_bytes=%zu\n", cycle, handles,
                            GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS), GetGuiResources(GetCurrentProcess(), GR_USEROBJECTS), memory.PrivateUsage);
            }
        }
        bar.surface_.paint = {};
        ASSERT_FALSE(intervals.empty());
        ASSERT_FALSE(paints.empty());
        std::ranges::sort(intervals);
        std::ranges::sort(paints);
        std::printf("Sidebar frames=%zu paint_p50_ms=%.3f paint_p95_ms=%.3f interval_p95_ms=%.3f interval_p99_ms=%.3f\n", paints.size(),
                    paints[paints.size() / 2], paints[paints.size() * 95 / 100], intervals[intervals.size() * 95 / 100],
                    intervals[intervals.size() * 99 / 100]);
    }
};

TEST_F(SidebarInteraction, RepeatedAnimatedCloseReleasesMouseWatchAndCapture) { SidebarTestAccess{}.CheckReopen(); }
TEST_F(SidebarInteraction, ClickDragAndShelfPreserveTheSelectedItemAndEditedFiles) { SidebarTestAccess{}.CheckActions(); }
TEST_F(SidebarInteraction, ScrollingBackReloadsEvictedThumbnails) { SidebarTestAccess{}.CheckThumbnails(); }
TEST_F(SidebarInteraction, SourceAndSizeChangesDiscardObsoleteWorkerResults) { SidebarTestAccess{}.CheckQueuedWork(); }

} // namespace atrium
