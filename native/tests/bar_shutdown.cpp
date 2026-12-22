#include "render/shutdown_wait.h"

#include <gtest/gtest.h>

#include <atomic>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace atrium;

namespace {

constexpr UINT kCaptureMsg = WM_APP + 0x70;
constexpr UINT kOtherMsg = WM_APP + 99;
constexpr UINT kSyncMsg = WM_APP + 100;

struct WindowState {
    HANDLE ack = nullptr;
    bool captureHandled = false;
    bool otherHandled = false;
    bool syncHandled = false;
};

LRESULT CALLBACK TestWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    auto* state = reinterpret_cast<WindowState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (state && msg == kCaptureMsg) {
        state->captureHandled = true;
        if (state->ack)
            SetEvent(state->ack);
        return 0;
    }
    if (state && msg == kOtherMsg) {
        state->otherHandled = true;
        return 0;
    }
    if (state && msg == kSyncMsg) {
        state->syncHandled = true;
        return 42;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

struct EventHandle {
    HANDLE handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    EventHandle() = default;
    ~EventHandle()
    {
        if (handle != nullptr)
            CloseHandle(handle);
    }

    EventHandle(const EventHandle&) = delete;
    EventHandle& operator=(const EventHandle&) = delete;
};

struct ShutdownTestWindow {
    std::wstring className;
    HINSTANCE instance = GetModuleHandleW(nullptr);
    EventHandle ack;
    WindowState state{};
    HWND hwnd = nullptr;
    ATOM atom = 0;

    ShutdownTestWindow() : className(L"AtriumBarShutdownTest_" + std::to_wstring(GetCurrentProcessId()))
    {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.hInstance = instance;
        wc.lpfnWndProc = &TestWndProc;
        wc.lpszClassName = className.c_str();
        atom = RegisterClassExW(&wc);
        if (atom != 0 && ack.handle != nullptr) {
            state.ack = ack.handle;
            hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, className.c_str(), L"BarShutdownTest", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, instance, nullptr);
            if (hwnd != nullptr)
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&state));
        }
    }

    ~ShutdownTestWindow()
    {
        if (hwnd != nullptr)
            DestroyWindow(hwnd);
        if (atom != 0)
            UnregisterClassW(className.c_str(), instance);
    }

    ShutdownTestWindow(const ShutdownTestWindow&) = delete;
    ShutdownTestWindow& operator=(const ShutdownTestWindow&) = delete;
};

TEST(BarShutdownTest, WaitCaptureAckOrQuit)
{
    EventHandle quit;
    EventHandle ack;
    EventHandle hold;
    EventHandle started;
    ASSERT_TRUE(quit.handle != nullptr && ack.handle != nullptr && hold.handle != nullptr && started.handle != nullptr) << "CreateEventW must succeed";

    SetEvent(quit.handle);
    const ULONGLONG t0 = GetTickCount64();
    const bool immediateQuit = !WaitCaptureAckOrQuit(quit.handle, ack.handle, 5000);
    const ULONGLONG dt0 = GetTickCount64() - t0;

    ResetEvent(quit.handle);
    std::thread quitter([q = quit.handle, h = hold.handle, s = started.handle] {
        SetEvent(s);
        WaitForSingleObject(h, 20);
        SetEvent(q);
    });
    ASSERT_EQ(WaitForSingleObject(started.handle, 5000), WAIT_OBJECT_0) << "quitter thread must start";
    const ULONGLONG t1 = GetTickCount64();
    const bool midQuit = !WaitCaptureAckOrQuit(quit.handle, ack.handle, 5000);
    const ULONGLONG dt1 = GetTickCount64() - t1;
    quitter.join();

    ResetEvent(quit.handle);
    SetEvent(ack.handle);
    const bool acked = WaitCaptureAckOrQuit(quit.handle, ack.handle, 5000);

    EXPECT_TRUE(immediateQuit) << "already-signaled quit must abort WaitCaptureAckOrQuit";
    EXPECT_LT(dt0, 2000u) << "already-signaled quit must abort WaitCaptureAckOrQuit well under 5000 ms";
    EXPECT_TRUE(midQuit) << "mid-wait quit must abort WaitCaptureAckOrQuit";
    EXPECT_LT(dt1, 2000u) << "mid-wait quit must abort WaitCaptureAckOrQuit well under 5000 ms";
    EXPECT_TRUE(acked) << "signaled ack without quit must return true";
}

TEST(BarShutdownTest, PreserveQuitAndFilterMessages)
{
    ShutdownTestWindow win;
    ASSERT_NE(win.atom, 0) << "RegisterClassExW must succeed";
    ASSERT_TRUE(win.ack.handle != nullptr && win.hwnd != nullptr) << "test window and event creation must succeed";

    EventHandle hold;
    ASSERT_NE(hold.handle, nullptr) << "CreateEventW(hold) must succeed";

    PostQuitMessage(77);
    std::thread quick([h = hold.handle] { WaitForSingleObject(h, 20); });
    const bool quitRunOk = WaitRenderShutdown(quick.native_handle(), win.hwnd, kCaptureMsg, 2000);
    quick.join();

    MSG emptyQuit{};
    const bool emptyQuitPreserved = PeekMessageW(&emptyQuit, nullptr, 0, 0, PM_REMOVE) != 0 && emptyQuit.message == WM_QUIT && emptyQuit.wParam == 77;

    ResetEvent(win.state.ack);
    win.state.captureHandled = false;
    win.state.otherHandled = false;

    PostQuitMessage(88);
    ASSERT_NE(PostMessageW(win.hwnd, kOtherMsg, 0, 0), 0) << "PostMessageW(kOtherMsg) must succeed";
    ASSERT_NE(PostMessageW(win.hwnd, kCaptureMsg, 1, 0), 0) << "PostMessageW(kCaptureMsg) must succeed";

    std::thread worker([ack = win.state.ack] { WaitForSingleObject(ack, 2000); });
    const bool stopped = WaitRenderShutdown(worker.native_handle(), win.hwnd, kCaptureMsg, 2000);
    worker.join();

    const bool ackSet = WaitForSingleObject(win.state.ack, 0) == WAIT_OBJECT_0;
    MSG other{};
    const bool otherQueued = PeekMessageW(&other, win.hwnd, kOtherMsg, kOtherMsg, PM_REMOVE) != 0;
    MSG mixedQuit{};
    const bool mixedQuitPreserved =
        PeekMessageW(&mixedQuit, nullptr, WM_QUIT, WM_QUIT, PM_REMOVE) != 0 && mixedQuit.message == WM_QUIT && mixedQuit.wParam == 88;

    EXPECT_TRUE(quitRunOk && emptyQuitPreserved) << "WaitRenderShutdown must leave pre-posted WM_QUIT untouched";
    EXPECT_TRUE(stopped) << "WaitRenderShutdown must succeed when captureMsg unblocks worker";
    EXPECT_TRUE(win.state.captureHandled && ackSet) << "WaitRenderShutdown must dispatch captureMsg and set ack";
    EXPECT_TRUE(!win.state.otherHandled && otherQueued) << "WaitRenderShutdown must not dispatch unrelated queued messages";
    EXPECT_TRUE(mixedQuitPreserved) << "WaitRenderShutdown must preserve WM_QUIT alongside queued messages";
}

TEST(BarShutdownTest, SyncSendMessageAndTimeout)
{
    ShutdownTestWindow win;
    ASSERT_NE(win.atom, 0) << "RegisterClassExW must succeed";
    ASSERT_TRUE(win.ack.handle != nullptr && win.hwnd != nullptr) << "test window and event creation must succeed";

    win.state.syncHandled = false;
    std::atomic<LRESULT> reply{0};
    std::thread sender([hwnd = win.hwnd, &reply] { reply = SendMessageW(hwnd, kSyncMsg, 0, 0); });
    const bool syncStopped = WaitRenderShutdown(sender.native_handle(), win.hwnd, kCaptureMsg, 2000);
    sender.join();

    win.state.otherHandled = false;
    ASSERT_NE(PostMessageW(win.hwnd, kOtherMsg, 0, 0), 0) << "PostMessageW(kOtherMsg) before timeout must succeed";
    EventHandle block;
    ASSERT_NE(block.handle, nullptr) << "CreateEventW(block) must succeed";
    std::thread stuck([b = block.handle] { WaitForSingleObject(b, 5000); });
    unsigned iterations = 0;
    const ULONGLONG t0 = GetTickCount64();
    const bool timedOut = !WaitRenderShutdown(stuck.native_handle(), win.hwnd, kCaptureMsg, 80, &iterations);
    const ULONGLONG dt = GetTickCount64() - t0;
    SetEvent(block.handle);
    stuck.join();

    MSG other{};
    const bool otherQueued = PeekMessageW(&other, win.hwnd, kOtherMsg, kOtherMsg, PM_REMOVE) != 0;

    EXPECT_TRUE(syncStopped && win.state.syncHandled && reply == 42) << "WaitRenderShutdown must service synchronous cross-thread SendMessage";
    EXPECT_TRUE(timedOut && dt < 1000) << "WaitRenderShutdown must return false on bounded timeout";
    EXPECT_TRUE(iterations > 0 && iterations < 20) << "WaitRenderShutdown must not busy-spin with unrelated posted messages queued";
    EXPECT_TRUE(!win.state.otherHandled && otherQueued) << "WaitRenderShutdown timeout must leave queued unrelated message intact";
}

TEST(BarShutdownTest, SharedShutdownDeadline)
{
    ShutdownTestWindow win;
    ASSERT_NE(win.atom, 0) << "RegisterClassExW must succeed";
    ASSERT_TRUE(win.ack.handle != nullptr && win.hwnd != nullptr) << "test window and event creation must succeed";

    struct Worker {
        EventHandle quit;
        EventHandle unblock;
        bool signaledFirst = false;
        std::thread thread;

        Worker() = default;
        ~Worker()
        {
            if (unblock.handle != nullptr)
                SetEvent(unblock.handle);
            if (quit.handle != nullptr)
                SetEvent(quit.handle);
            if (thread.joinable())
                thread.join();
        }

        Worker(const Worker&) = delete;
        Worker& operator=(const Worker&) = delete;
    };

    std::vector<std::unique_ptr<Worker>> workers;
    for (int i = 0; i < 3; ++i) {
        auto w = std::make_unique<Worker>();
        ASSERT_TRUE(w->quit.handle != nullptr && w->unblock.handle != nullptr) << "CreateEventW must succeed";
        w->thread = std::thread([q = w->quit.handle, u = w->unblock.handle, i] {
            if (i < 2) {
                WaitForSingleObject(q, 5000);
            } else {
                HANDLE hs[] = {u};
                WaitForMultipleObjects(1, hs, FALSE, 5000);
            }
        });
        workers.push_back(std::move(w));
    }
    const ULONGLONG t0 = GetTickCount64();
    const bool stopped = StopWithinDeadline(
        workers, 140,
        [](const auto& w) {
            w->signaledFirst = true;
            SetEvent(w->quit.handle);
        },
        [hwnd = win.hwnd](const auto& w, DWORD ms) {
            if (!WaitRenderShutdown(w->thread.native_handle(), hwnd, kCaptureMsg, ms))
                return false;
            if (w->thread.joinable())
                w->thread.join();
            return true;
        });
    const ULONGLONG elapsed = GetTickCount64() - t0;
    const bool allSignaled = workers[0]->signaledFirst && workers[1]->signaledFirst && workers[2]->signaledFirst;
    const bool firstTwoJoined = !workers[0]->thread.joinable() && !workers[1]->thread.joinable();
    SetEvent(workers[2]->unblock.handle);
    if (workers[2]->thread.joinable())
        workers[2]->thread.join();

    EXPECT_TRUE(!stopped && allSignaled && firstTwoJoined && elapsed < 320)
        << "StopWithinDeadline must signal all workers upfront and bound total wait to one deadline";
}

TEST(BarShutdownTest, CollectSlowRetirement)
{
    struct FakeBar {
        EventHandle done;
        bool slow = false;
        std::thread thread;

        FakeBar() = default;
        ~FakeBar()
        {
            if (thread.joinable())
                thread.join();
        }

        FakeBar(const FakeBar&) = delete;
        FakeBar& operator=(const FakeBar&) = delete;
    };

    EventHandle hold;
    ASSERT_NE(hold.handle, nullptr) << "CreateEventW(hold) must succeed";
    std::vector<std::unique_ptr<FakeBar>> retired, draining;
    for (int i = 0; i < 2; ++i) {
        auto b = std::make_unique<FakeBar>();
        ASSERT_NE(b->done.handle, nullptr) << "CreateEventW(done) must succeed";
        b->slow = (i == 1);
        b->thread = std::thread([d = b->done.handle, h = hold.handle, slow = b->slow] {
            if (slow)
                WaitForSingleObject(h, 5000);
            SetEvent(d);
        });
        retired.push_back(std::move(b));
    }
    const ULONGLONG t0 = GetTickCount64();
    CollectSlowWithinDeadline(retired, draining, 80, [](const auto& b, DWORD ms) {
        if (WaitForSingleObject(b->done.handle, ms) != WAIT_OBJECT_0)
            return false;
        b->thread.join();
        return true;
    });
    const ULONGLONG dt = GetTickCount64() - t0;
    SetEvent(hold.handle);
    EXPECT_TRUE(retired.empty() && draining.size() == 1 && draining[0]->slow && dt < 250)
        << "CollectSlowWithinDeadline must move only slow bars into draining within shared budget";
    for (auto& b : draining) {
        if (b->thread.joinable())
            b->thread.join();
    }
}

} // namespace
