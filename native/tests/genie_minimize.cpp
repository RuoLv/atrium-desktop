#include "ui/genie_minimize.h"

#include "clock.h"
#include "render/genie_renderer.h"
#include "shell/process_integrity.h"

#include <dwmapi.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <memory>
#include <vector>

namespace atrium {

struct GenieMinimizeTestAccess {
    static size_t HardwareFlightCount(const GenieMinimize& g) { return g.hwFlights_.size(); }
    static bool HasHardwareFlightFor(const GenieMinimize& g, HWND h)
    {
        return std::ranges::any_of(g.hwFlights_, [h](const GenieMinimize::HardwareFlight& f) { return f.window == h; });
    }
    static void LaunchFlight(GenieMinimize& g, HWND window, const std::shared_ptr<const WindowPicture>& pic, uint64_t pictureId, RECT from, RECT to,
                             std::function<void()> cb, bool isRestore, bool waitForCover)
    {
        GenieMinimize::CachedPictureHit hit{pic, from, pictureId};
        g.LaunchHardwareFlight(window, hit, to, std::move(cb), isRestore, waitForCover);
    }
    static void Tick(GenieMinimize& g, double nowMs) { g.TickHardwareFlights(nowMs); }
    static void HoldWithPicture(GenieMinimize& g, HWND window, RECT frame, RECT target, const std::shared_ptr<const WindowPicture>& pic)
    {
        WindowSnapshotKey key{};
        ASSERT_TRUE(QueryWindowSnapshotKey(window, 1, key));
        ASSERT_TRUE(g.pictureCache_.Put(key, frame, pic));
        g.front_ = window;
        g.Hold(window, target);
    }
};

} // namespace atrium

using namespace atrium;

namespace {

struct ScopedHwnd {
    HWND hwnd = nullptr;
    explicit ScopedHwnd(HWND h = nullptr) noexcept : hwnd(h) {}
    ScopedHwnd(const ScopedHwnd&) = delete;
    ScopedHwnd& operator=(const ScopedHwnd&) = delete;
    ScopedHwnd(ScopedHwnd&&) = delete;
    ScopedHwnd& operator=(ScopedHwnd&&) = delete;
    ~ScopedHwnd()
    {
        if (hwnd)
            DestroyWindow(hwnd);
    }
};

TEST(GenieMinimizeTest, MinimizableWindowCandidateRules)
{
    constexpr LONG kW = 1280, kH = 800;

    // Standard captioned desktop app.
    EXPECT_TRUE(IsMinimizableWindowCandidate(WS_OVERLAPPEDWINDOW, 0, false, kW, kH));

    // Qt / WPS frameless window: no WS_CAPTION, has WS_MINIMIZEBOX.
    EXPECT_TRUE(IsMinimizableWindowCandidate(WS_POPUP | WS_MINIMIZEBOX | WS_SYSMENU, 0, false, kW, kH));

    // Resizable frameless app window without WS_CAPTION or WS_MINIMIZEBOX.
    EXPECT_TRUE(IsMinimizableWindowCandidate(WS_POPUP | WS_THICKFRAME, 0, false, kW, kH));

    // WeCom-style owned window with WS_EX_APPWINDOW taskbar identity.
    EXPECT_TRUE(IsMinimizableWindowCandidate(WS_POPUP | WS_MINIMIZEBOX, WS_EX_APPWINDOW, true, kW, kH));
    EXPECT_TRUE(IsMinimizableWindowCandidate(WS_POPUP, WS_EX_APPWINDOW, true, kW, kH));

    // Tool windows, child windows, click-through overlays, and non-app popups must be rejected.
    EXPECT_FALSE(IsMinimizableWindowCandidate(WS_OVERLAPPEDWINDOW, WS_EX_TOOLWINDOW, false, kW, kH));
    EXPECT_FALSE(IsMinimizableWindowCandidate(WS_POPUP | WS_MINIMIZEBOX, WS_EX_TOOLWINDOW, false, kW, kH));
    EXPECT_FALSE(IsMinimizableWindowCandidate(WS_CHILD | WS_CAPTION, 0, false, kW, kH));
    EXPECT_FALSE(IsMinimizableWindowCandidate(WS_POPUP | WS_BORDER, 0, false, kW, kH));
    EXPECT_FALSE(IsMinimizableWindowCandidate(WS_POPUP | WS_CAPTION, 0, true, kW, kH));
    EXPECT_FALSE(IsMinimizableWindowCandidate(WS_POPUP | WS_MINIMIZEBOX, WS_EX_NOACTIVATE, false, kW, kH));
    EXPECT_FALSE(IsMinimizableWindowCandidate(WS_POPUP | WS_CAPTION, WS_EX_TRANSPARENT | WS_EX_LAYERED, false, kW, kH));
    EXPECT_FALSE(IsMinimizableWindowCandidate(WS_POPUP | WS_THICKFRAME, WS_EX_TOPMOST, false, kW, kH));
    EXPECT_FALSE(IsMinimizableWindowCandidate(WS_OVERLAPPEDWINDOW, 0, false, 0, 0));
}

TEST(GenieMinimizeTest, ProtectedGenieWindowClasses)
{
    EXPECT_TRUE(IsProtectedGenieWindowClass(L""));
    EXPECT_TRUE(IsProtectedGenieWindowClass(L"Shell_TrayWnd"));
    EXPECT_TRUE(IsProtectedGenieWindowClass(L"Shell_SecondaryTrayWnd"));
    EXPECT_TRUE(IsProtectedGenieWindowClass(L"Progman"));
    EXPECT_TRUE(IsProtectedGenieWindowClass(L"WorkerW"));
    EXPECT_TRUE(IsProtectedGenieWindowClass(L"Windows.UI.Core.CoreWindow"));
    EXPECT_TRUE(IsProtectedGenieWindowClass(L"tooltips_class32"));
    EXPECT_TRUE(IsProtectedGenieWindowClass(L"SysShadow"));
    EXPECT_TRUE(IsProtectedGenieWindowClass(L"#32768"));
    EXPECT_TRUE(IsProtectedGenieWindowClass(L"IME"));
    EXPECT_TRUE(IsProtectedGenieWindowClass(L"MSCTFIME UI"));
    EXPECT_TRUE(IsProtectedGenieWindowClass(L"GDI+ Window"));

    EXPECT_FALSE(IsProtectedGenieWindowClass(L"Qt652QWindowIcon"));
    EXPECT_FALSE(IsProtectedGenieWindowClass(L"WeWorkWindow"));
    EXPECT_FALSE(IsProtectedGenieWindowClass(L"Chrome_WidgetWin_1"));
}

TEST(GenieMinimizeTest, LiveHwndMinimizableChecks)
{
    EXPECT_FALSE(IsGenieMinimizableWindow(nullptr));

    const HINSTANCE inst = GetModuleHandleW(nullptr);

    // Hidden owner window (simulates WeCom hidden owner).
    ScopedHwnd hiddenOwner{CreateWindowExW(0, L"STATIC", L"HiddenOwner", WS_POPUP, -30000, -30000, 100, 100, nullptr, nullptr, inst, nullptr)};
    ASSERT_NE(hiddenOwner.hwnd, nullptr);
    EXPECT_FALSE(IsGenieMinimizableWindow(hiddenOwner.hwnd));

    // Visible frameless window with WS_MINIMIZEBOX (WPS / Qt style).
    ScopedHwnd framelessMin{
        CreateWindowExW(0, L"STATIC", L"FramelessMin", WS_POPUP | WS_MINIMIZEBOX | WS_VISIBLE, -30000, -30000, 400, 300, nullptr, nullptr, inst, nullptr)};
    ASSERT_NE(framelessMin.hwnd, nullptr);
    EXPECT_TRUE(IsGenieMinimizableWindow(framelessMin.hwnd));

    // Visible owned WS_EX_APPWINDOW (WeCom style).
    ScopedHwnd ownedApp{
        CreateWindowExW(WS_EX_APPWINDOW, L"STATIC", L"OwnedApp", WS_POPUP | WS_VISIBLE, -30000, -30000, 400, 300, hiddenOwner.hwnd, nullptr, inst, nullptr)};
    ASSERT_NE(ownedApp.hwnd, nullptr);
    EXPECT_TRUE(IsGenieMinimizableWindow(ownedApp.hwnd));

    // Owned popup without WS_EX_APPWINDOW must be rejected.
    ScopedHwnd ownedPopup{
        CreateWindowExW(0, L"STATIC", L"OwnedPopup", WS_POPUP | WS_CAPTION | WS_VISIBLE, -30000, -30000, 400, 300, hiddenOwner.hwnd, nullptr, inst, nullptr)};
    ASSERT_NE(ownedPopup.hwnd, nullptr);
    EXPECT_FALSE(IsGenieMinimizableWindow(ownedPopup.hwnd));

    // Tool window must be rejected even when visible and captioned.
    ScopedHwnd toolWin{CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"ToolWin", WS_POPUP | WS_CAPTION | WS_VISIBLE, -30000, -30000, 400, 300, nullptr, nullptr,
                                       inst, nullptr)};
    ASSERT_NE(toolWin.hwnd, nullptr);
    EXPECT_FALSE(IsGenieMinimizableWindow(toolWin.hwnd));

    // Tooltip class must be rejected.
    ScopedHwnd tooltip{
        CreateWindowExW(WS_EX_TOPMOST, L"tooltips_class32", L"Tip", WS_POPUP | WS_VISIBLE, -30000, -30000, 200, 40, nullptr, nullptr, inst, nullptr)};
    if (tooltip.hwnd)
        EXPECT_FALSE(IsGenieMinimizableWindow(tooltip.hwnd));

    // Cloaked window must be rejected.
    ScopedHwnd cloaked{CreateWindowExW(0, L"STATIC", L"Cloaked", WS_OVERLAPPEDWINDOW | WS_VISIBLE, -30000, -30000, 400, 300, nullptr, nullptr, inst, nullptr)};
    ASSERT_NE(cloaked.hwnd, nullptr);
    const BOOL cloakOn = TRUE;
    if (SUCCEEDED(DwmSetWindowAttribute(cloaked.hwnd, DWMWA_CLOAK, &cloakOn, sizeof(cloakOn))))
        EXPECT_FALSE(IsGenieMinimizableWindow(cloaked.hwnd));
}

TEST(GenieMinimizeTest, FailedSnapshotImmediateFallback)
{
    const HWND pending = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1234));
    const HWND other = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x5678));

    // Failed capture matching the active pending window and requestId triggers RunPending() immediately.
    EXPECT_TRUE(ShouldRunPendingOnSnapshotFailure(pending, pending, 42, 42, false));

    // Stale Watch() (requestId == 0), older requestIds, and unset pendingRequestId must not trigger fallback.
    EXPECT_FALSE(ShouldRunPendingOnSnapshotFailure(pending, pending, 0, 42, false));
    EXPECT_FALSE(ShouldRunPendingOnSnapshotFailure(pending, pending, 41, 42, false));
    EXPECT_FALSE(ShouldRunPendingOnSnapshotFailure(pending, pending, 42, 0, false));
    EXPECT_FALSE(ShouldRunPendingOnSnapshotFailure(pending, pending, 0, 0, false));

    // Successful captures, unrelated windows, and null handles must not trigger the failure fallback.
    EXPECT_FALSE(ShouldRunPendingOnSnapshotFailure(pending, pending, 42, 42, true));
    EXPECT_FALSE(ShouldRunPendingOnSnapshotFailure(other, pending, 42, 42, false));
    EXPECT_FALSE(ShouldRunPendingOnSnapshotFailure(nullptr, pending, 42, 42, false));
    EXPECT_FALSE(ShouldRunPendingOnSnapshotFailure(pending, nullptr, 42, 42, false));
    EXPECT_FALSE(ShouldRunPendingOnSnapshotFailure(nullptr, nullptr, 42, 42, false));
}

TEST(GenieMinimizeTest, SameProcessWindowNotHigherIntegrity)
{
    const HINSTANCE inst = GetModuleHandleW(nullptr);
    ScopedHwnd sameProc{CreateWindowExW(0, L"STATIC", L"SameProc", WS_POPUP, -30000, -30000, 200, 200, nullptr, nullptr, inst, nullptr)};
    ASSERT_NE(sameProc.hwnd, nullptr);
    EXPECT_FALSE(WindowHasHigherIntegrity(sameProc.hwnd));
}

TEST(GenieMinimizeTest, RendererRejectsZeroPictureIdSafely)
{
    Gpu gpu = Gpu::ForWarp();
    ASSERT_NE(gpu.device.get(), nullptr);

    D3D11_TEXTURE2D_DESC td{};
    td.Width = 128;
    td.Height = 128;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc = {1, 0};
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    winrt::com_ptr<ID3D11Texture2D> targetTex;
    winrt::com_ptr<ID3D11RenderTargetView> targetRtv;
    ASSERT_HRESULT_SUCCEEDED(gpu.device->CreateTexture2D(&td, nullptr, targetTex.put()));
    ASSERT_HRESULT_SUCCEEDED(gpu.device->CreateRenderTargetView(targetTex.get(), nullptr, targetRtv.put()));

    GenieRenderer renderer(std::move(gpu));
    auto img = std::make_shared<const IconImage>(IconImage::FromBgra(32, 32, std::vector<uint8_t>(32u * 32u * 4u, 0xFF)));

    GenieSceneSnapshot scene;
    scene.seq = 1;
    scene.overlayBounds = {0, 0, 128, 128};
    GenieFlightDraw flight;
    flight.flightId = 1;
    flight.pictureId = 0; // must be safely rejected without dangling SRV pointer
    flight.image = img;
    flight.picWidth = 32;
    flight.picHeight = 32;
    flight.padPx = 0;
    flight.fromRect = {10, 10, 90, 90};
    flight.toRect = {48, 110, 80, 126};
    flight.phase = GenieFlightPhase::Flying;
    flight.phaseStartMs = 0.0;
    flight.flightMs = 100.0;
    scene.flights.push_back(flight);

    bool deviceLost = true;
    EXPECT_TRUE(renderer.DrawIntoTarget(scene, 20.0, targetRtv.get(), {0, 0, 128, 128}, deviceLost));
    EXPECT_FALSE(deviceLost);

    // Prime with an invalid overlay window must also cleanly release surface resources without crashing.
    GenieSceneSnapshot primeScene;
    primeScene.seq = 2;
    primeScene.overlayHwnd = nullptr;
    primeScene.overlayBounds = {0, 0, 128, 128};
    primeScene.primes.push_back(flight);
    const GenieRenderer::RenderResult primeRes = renderer.Render(primeScene, 30.0, nullptr);
    EXPECT_EQ(primeRes.status, GenieRenderer::RenderStatus::Ok);
}

struct FakeGenieHost : public GenieHost {
    std::vector<GenieSceneSnapshot> scenes;
    int clears = 0;
    void SetGenieOverlay(HWND, uint64_t) override {}
    void SubmitGenieFlights(GenieSceneSnapshot scene) override { scenes.push_back(std::move(scene)); }
    void ClearGenieFlights() override { ++clears; }
};

TEST(GenieMinimizeTest, OwnerActivationBeforeMinimizeKeepsLastIconPosition)
{
    const HINSTANCE inst = GetModuleHandleW(nullptr);
    ScopedHwnd owner{CreateWindowExW(0, L"STATIC", L"Owner", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, inst, nullptr)};
    ASSERT_NE(owner.hwnd, nullptr);
    FakeGenieHost host;
    GenieMinimize genie(inst, [](HWND) -> std::optional<RECT> { return std::nullopt; }, [](HWND) { return false; });
    genie.SetHardwareHost(&host);
    genie.SetEnabled(true);
    const RECT target{10, 700, 58, 748};
    auto picture = std::make_shared<WindowPicture>();
    picture->ok = true;
    picture->width = picture->height = 32;
    picture->image = IconImage::FromBgra(36, 36, std::vector<uint8_t>(36u * 36u * 4u, 0xFF));
    GenieMinimizeTestAccess::HoldWithPicture(genie, owner.hwnd, {100, 100, 300, 300}, target, picture);
    genie.Foreground(owner.hwnd);
    genie.Minimizing(owner.hwnd);
    ASSERT_FALSE(host.scenes.empty());
    ASSERT_EQ(host.scenes.back().flights.size(), 1U);
    EXPECT_TRUE(EqualRect(&host.scenes.back().flights.front().toRect, &target));
}

TEST(GenieMinimizeTest, TickHardwareFlightsPrunesBeforeReentrantCallback)
{
    const HINSTANCE inst = GetModuleHandleW(nullptr);
    ScopedHwnd winA{CreateWindowExW(0, L"STATIC", L"WinA", WS_POPUP, -30000, -30000, 200, 200, nullptr, nullptr, inst, nullptr)};
    ScopedHwnd winB{CreateWindowExW(0, L"STATIC", L"WinB", WS_POPUP, -30000, -30000, 200, 200, nullptr, nullptr, inst, nullptr)};
    ScopedHwnd winC{CreateWindowExW(0, L"STATIC", L"WinC", WS_POPUP, -30000, -30000, 200, 200, nullptr, nullptr, inst, nullptr)};
    ASSERT_TRUE(winA.hwnd && winB.hwnd && winC.hwnd);

    FakeGenieHost host;
    GenieMinimize genie(inst, [](HWND) -> std::optional<RECT> { return RECT{10, 700, 58, 748}; }, [](HWND) { return false; });
    genie.SetHardwareHost(&host);
    genie.SetEnabled(true);
    genie.SetTiming(100.0, 50.0);

    auto pic = std::make_shared<WindowPicture>();
    pic->ok = true;
    pic->width = 32;
    pic->height = 32;
    pic->image = IconImage::FromBgra(36, 36, std::vector<uint8_t>(36u * 36u * 4u, 0xFF));

    const RECT from{100, 100, 300, 300};
    const RECT to{10, 700, 58, 748};

    // Launch winC without CoverWait so it completes once we advance well past ClockMs() + flightMs.
    GenieMinimizeTestAccess::LaunchFlight(genie, winC.hwnd, pic, 1, from, to, nullptr, false, false);
    // Launch winA with CoverWait; when coverTimeout expires, its callback re-entrantly launches winB.
    bool reentrantRan = false;
    GenieMinimizeTestAccess::LaunchFlight(
        genie, winA.hwnd, pic, 2, from, to,
        [&] {
            reentrantRan = true;
            GenieMinimizeTestAccess::LaunchFlight(genie, winB.hwnd, pic, 3, from, to, nullptr, false, false);
        },
        false, true);

    ASSERT_EQ(GenieMinimizeTestAccess::HardwareFlightCount(genie), 2u);

    // Advance past coverTimeoutMs (120 ms) and flightMs (100 ms): completed flights are pruned before
    // due callbacks run, so winB launched inside winA's callback must survive.
    GenieMinimizeTestAccess::Tick(genie, ClockMs() + 1000.0);

    EXPECT_TRUE(reentrantRan);
    EXPECT_FALSE(GenieMinimizeTestAccess::HasHardwareFlightFor(genie, winC.hwnd)) << "completed flight must be pruned";
    EXPECT_TRUE(GenieMinimizeTestAccess::HasHardwareFlightFor(genie, winB.hwnd))
        << "re-entrantly launched flight inside due callback must not be orphaned/erased";

    genie.SetEnabled(false);
    genie.SetHardwareHost(nullptr);
}

TEST(GenieMinimizeTest, SelectGenieTargetPrefersWindowDisplayAndKeepsHiddenCenter)
{
    auto* m1 = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(1));
    auto* m2 = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(2));
    auto* m3 = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(3));
    const RECT icon1{100, 1020, 148, 1068}, bar1{20, 1012, 620, 1076}, center1{319, 1043, 321, 1045};
    const RECT icon2{2020, 1020, 2068, 1068}, bar2{1940, 1012, 2540, 1076}, center2{2239, 1043, 2241, 1045};
    auto eq = [](const std::optional<RECT>& got, const RECT& want) { return got.has_value() && EqualRect(&*got, &want) != FALSE; };

    const std::array bothSeen{GenieBarCandidate{m1, true, true, true, icon1, bar1}, GenieBarCandidate{m2, true, true, true, icon2, bar2}};
    EXPECT_TRUE(eq(SelectGenieTarget(bothSeen, m2), icon2));
    EXPECT_TRUE(eq(SelectGenieTarget(bothSeen, m3), icon1));
    EXPECT_TRUE(eq(SelectGenieTarget(bothSeen, nullptr), icon1));

    const std::array hiddenOnM2{GenieBarCandidate{m1, true, true, true, icon1, bar1}, GenieBarCandidate{m2, true, false, true, icon2, bar2}};
    EXPECT_TRUE(eq(SelectGenieTarget(hiddenOnM2, m2), center2));

    const std::array m2NotListing{GenieBarCandidate{m1, true, false, true, icon1, bar1}, GenieBarCandidate{m2, true, true, false, icon2, bar2},
                                  GenieBarCandidate{m2, false, true, true, icon2, bar2}};
    EXPECT_TRUE(eq(SelectGenieTarget(m2NotListing, m2), center1));

    const std::array none{GenieBarCandidate{m1, false, true, true, icon1, bar1}, GenieBarCandidate{m2, true, true, false, icon2, bar2}};
    EXPECT_FALSE(SelectGenieTarget(none, m2).has_value());
}

} // namespace
