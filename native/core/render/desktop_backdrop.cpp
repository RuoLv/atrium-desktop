#include "desktop_backdrop.h"

#include "desktop_backdrop_target.h"
#include "../log.h"
#include "../clock.h"

#include <dwmapi.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.Collections.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <unordered_map>
#include <utility>

namespace wgc = winrt::Windows::Graphics::Capture;
namespace wgd = winrt::Windows::Graphics::DirectX;

namespace atrium {

namespace {

constexpr double kRetryMs = 2000;   // the desktop window is gone (Explorer restarting)
constexpr double kTargetCheckMs = 2000;
constexpr double kFailedWorkerBackoffMs = 300000.0;

bool HasVisibleWallpaperChild(HWND parent)
{
    for (HWND child = FindWindowExW(parent, nullptr, nullptr, nullptr); child; child = FindWindowExW(parent, child, nullptr, nullptr)) {
        if (!IsWindowVisible(child))
            continue;
        wchar_t cls[32] = {};
        if (GetClassNameW(child, cls, int(std::size(cls))) && wcscmp(cls, L"SHELLDLL_DefView") == 0)
            continue;
        RECT r{};
        if (GetWindowRect(child, &r) && (r.right - r.left) >= 64 && (r.bottom - r.top) >= 64)
            return true;
    }
    return false;
}

DesktopBackdropTarget ResolveDesktopBackdropTarget(HWND skipWorker)
{
    std::vector<DesktopHostCandidate> candidates;
    EnumWindows(
        [](HWND h, LPARAM lp) -> BOOL {
            wchar_t cls[32] = {};
            if (!GetClassNameW(h, cls, int(std::size(cls))))
                return TRUE;
            const bool isProgman = wcscmp(cls, L"Progman") == 0;
            if (!isProgman && wcscmp(cls, L"WorkerW") != 0)
                return TRUE;
            DesktopHostCandidate c;
            c.hwnd = h;
            c.isProgman = isProgman;
            c.hasDefView = FindWindowExW(h, nullptr, L"SHELLDLL_DefView", nullptr) != nullptr;
            c.visible = IsWindowVisible(h) != FALSE;
            BOOL cloaked = FALSE;
            if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))))
                c.cloaked = cloaked != FALSE;
            GetWindowRect(h, &c.rect);
            if (!isProgman && !c.hasDefView && c.visible && !c.cloaked)
                c.hasVisibleChild = HasVisibleWallpaperChild(h);
            reinterpret_cast<std::vector<DesktopHostCandidate>*>(lp)->push_back(c);
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&candidates));
    return SelectDesktopBackdropTarget(candidates, skipWorker);
}

bool ExtractDesktopFrame(wgc::Direct3D11CaptureFramePool& pool, const wgd::Direct3D11::IDirect3DDevice& device, HWND desktop,
                         winrt::Windows::Graphics::SizeInt32& size, POINT& origin, wgc::Direct3D11CaptureFrame& outFrame,
                         winrt::com_ptr<ID3D11Texture2D>& outTex, RECT& outDirty)
{
    wgc::Direct3D11CaptureFrame latest{nullptr};
    try {
        while (auto f = pool.TryGetNextFrame()) {
            if (latest)
                latest.Close();
            latest = f;
        }
        if (!latest)
            return false;
        const auto cs = latest.ContentSize();
        if (cs.Width <= 0 || cs.Height <= 0) {
            latest.Close();
            return false;
        }
        outTex = cs.Width == size.Width && cs.Height == size.Height ? CaptureFrameTexture(latest, cs) : nullptr;
        if (!outTex) {
            // A static desktop may not change again. Return the old buffer and request a fresh frame.
            std::exchange(latest, nullptr).Close();
            pool.Recreate(device, wgd::DirectXPixelFormat::B8G8R8A8UIntNormalized, 1, cs);
            size = cs;
            return false;
        }
    } catch (const winrt::hresult_error& e) {
        if (latest)
            latest.Close();
        Log(L"render: desktop frame extraction failed (0x%08X)", static_cast<unsigned>(e.code()));
        return false;
    }
    RECT r{};
    GetWindowRect(desktop, &r);
    origin = POINT{r.left, r.top};
    // Where this frame differs from the last one; all of it when Windows cannot say.
    const RECT whole{r.left, r.top, r.left + size.Width, r.top + size.Height};
    outDirty = whole;
    try {
        // Older Windows versions have no dirty-region interface. Avoid an exception on every video frame.
        auto frame2 = latest.try_as<wgc::IDirect3D11CaptureFrame2>();
        auto regions = frame2 ? frame2.DirtyRegions() : nullptr;
        if (regions && regions.Size() > 0) {
            outDirty = RECT{LONG_MAX, LONG_MAX, LONG_MIN, LONG_MIN};
            for (const auto& d : regions)
                outDirty = RECT{std::min(outDirty.left, LONG(r.left + d.X)), std::min(outDirty.top, LONG(r.top + d.Y)),
                                std::max(outDirty.right, LONG(r.left + d.X + d.Width)), std::max(outDirty.bottom, LONG(r.top + d.Y + d.Height))};
        }
    } catch (const winrt::hresult_error&) {
        outDirty = whole;
    }
    outFrame = std::move(latest);
    return true;
}

struct ApartmentGuard {
    ApartmentGuard() { winrt::init_apartment(winrt::apartment_type::multi_threaded); }
    ~ApartmentGuard() { winrt::uninit_apartment(); }
    ApartmentGuard(const ApartmentGuard&) = delete;
    ApartmentGuard& operator=(const ApartmentGuard&) = delete;
};

void CloseWgcObjects(wgc::GraphicsCaptureItem& item, wgc::Direct3D11CaptureFramePool& pool, wgc::GraphicsCaptureSession& session)
{
    try {
        if (session)
            session.Close();
        if (pool)
            pool.Close();
    } catch (const winrt::hresult_error&) {
    }
    session = nullptr;
    pool = nullptr;
    item = nullptr;
}

bool SubmitThreadpoolTask(std::function<void()> task)
{
    static std::mutex lock;
    static std::unordered_map<void*, std::shared_ptr<std::function<void()>>> jobs;
    auto job = std::make_shared<std::function<void()>>(std::move(task));
    {
        std::lock_guard g(lock);
        jobs.emplace(job.get(), job);
    }
    auto callback = [](PTP_CALLBACK_INSTANCE, PVOID ctx) {
        std::shared_ptr<std::function<void()>> local;
        {
            std::lock_guard g(lock);
            if (auto it = jobs.find(ctx); it != jobs.end()) {
                local = std::move(it->second);
                jobs.erase(it);
            }
        }
        if (local)
            (*local)();
    };
    if (!TrySubmitThreadpoolCallback(callback, job.get(), nullptr)) {
        std::lock_guard g(lock);
        jobs.erase(job.get());
        return false;
    }
    return true;
}

void RetireCaptureObjects(wgc::GraphicsCaptureItem item, wgc::Direct3D11CaptureFramePool pool, wgc::GraphicsCaptureSession session)
{
    if (!item && !pool && !session)
        return;
    if (!SubmitThreadpoolTask([item, pool, session]() mutable {
            ApartmentGuard apartment;
            CloseWgcObjects(item, pool, session);
        })) {
        CloseWgcObjects(item, pool, session);
    }
}

} // namespace

DesktopBackdrop::DesktopBackdrop(const Gpu& gpu, HANDLE frameEvent) : gpu_(gpu), frameEvent_(frameEvent)
{
    auto dxgi = gpu.device.as<IDXGIDevice>();
    winrt::com_ptr<::IInspectable> inspectable;
    winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dxgi.get(), inspectable.put()));
    device_ = inspectable.as<wgd::Direct3D11::IDirect3DDevice>();
}

DesktopBackdrop::~DesktopBackdrop()
{
    StopCapture();
    StopWallpaper();
    std::vector<HANDLE> pending;
    for (const auto& r : retired_) {
        if (r->stop)
            SetEvent(r->stop);
        if (r->done && pending.size() < MAXIMUM_WAIT_OBJECTS)
            pending.push_back(r->done);
    }
    if (!pending.empty())
        WaitForMultipleObjects(static_cast<DWORD>(pending.size()), pending.data(), TRUE, 250);
    // Bounded wait avoids blocking shutdown if Explorer hangs; threadpool callbacks keep their own shared_ptr.
    ReclaimRetired();
    retired_.clear();
}

void DesktopBackdrop::SetPaused(bool paused)
{
    if (paused_ == paused)
        return;
    paused_ = paused;
    if (paused_) {
        StopCapture();
        StopWallpaper();
    } else {
        retryMs_ = 0;
        targetCheckMs_ = 0;
    }
}

bool DesktopBackdrop::Pending() const
{
    if (paused_ || mode_.empty() || mode_ == L"off")
        return false;
    if (mode_ == L"wallpaper")
        return !texture_;
    return starting_ != nullptr || !session_ || !texture_;
}

void DesktopBackdrop::Update(const std::wstring& mode)
{
    ReclaimRetired();
    const std::wstring want = mode == L"wallpaper" || mode == L"off" ? mode : L"desktop";
    if (want != mode_) {
        StopCapture();
        StopWallpaper();
        if (mode_ == L"off" || want == L"off" || want == L"wallpaper")
            texture_ = nullptr; // not a picture of what comes next
        mode_ = want;
        retryMs_ = 0;
        consecutiveProgmanFailures_ = 0;
        lastLoggedFail_ = {};
    }
    if (paused_) {
        StopCapture();
        StopWallpaper();
        return;
    }
    if (mode_ == L"wallpaper" && !wallpaper_)
        StartWallpaper();
    if (mode_ == L"desktop")
        UpdateDesktopMode();
    if (std::unique_ptr<Picture> pic = TakePicture(); pic && (mode_ == L"wallpaper" || !session_))
        UploadWallpaperPicture(std::move(pic));
}

void DesktopBackdrop::UpdateDesktopMode()
{
    if (session_ && (CaptureClosed() || !IsWindow(desktop_))) {
        Log(L"render: the desktop window went away; capturing it again soon");
        const double livedMs = ClockMs() - captureStartedAtMs_;
        StopCapture();
        if (livedMs >= 10000.0) {
            consecutiveProgmanFailures_ = 0;
            retryMs_ = ClockMs() + kRetryMs;
        } else {
            consecutiveProgmanFailures_ = std::min(consecutiveProgmanFailures_ + 1, 100);
            retryMs_ = ClockMs() + ComputeDesktopBackdropRetryDelayMs(consecutiveProgmanFailures_);
        }
        lastLoggedFail_ = {};
    }
    CheckCaptureTarget();
    if (!session_ && (starting_ || ClockMs() >= retryMs_)) {
        const bool wasStarting = starting_ != nullptr;
        if (StartCapture()) {
            StopWallpaper();
        } else {
            if (wasStarting && !starting_ && retryMs_ < ClockMs())
                retryMs_ = ClockMs() + kRetryMs; // it failed: again in a while
            if (!wallpaper_)
                StartWallpaper(); // meanwhile, the wallpaper files
        }
    }
    if (session_) {
        if (consecutiveProgmanFailures_ != 0 && ClockMs() - captureStartedAtMs_ >= 10000.0)
            consecutiveProgmanFailures_ = 0;
        wgc::Direct3D11CaptureFrame frame{nullptr};
        winrt::com_ptr<ID3D11Texture2D> tex;
        RECT dirty{};
        if (ExtractDesktopFrame(pool_, device_, desktop_, size_, origin_, frame, tex, dirty)) {
            Store(tex.get());
            Changed(dirty);
            tex = nullptr;
            frame.Close();
        }
    }
}

void DesktopBackdrop::Changed(const RECT& rect)
{
    changes_.push_back({version_, rect});
    if (changes_.size() > 32)
        changes_.erase(changes_.begin());
}

bool DesktopBackdrop::ChangedSince(unsigned version, const RECT& area) const
{
    if (version == version_)
        return false;
    // Pictures older than what is kept: assume they changed it.
    if (changes_.empty() || changes_.front().version > version + 1)
        return true;
    RECT overlap;
    for (const Change& c : changes_)
        if (c.version > version && IntersectRect(&overlap, &c.rect, &area))
            return true;
    return false;
}

DesktopBackdrop::ClosedState::ClosedState(HANDLE frameEvent)
{
    if (frameEvent)
        DuplicateHandle(GetCurrentProcess(), frameEvent, GetCurrentProcess(), &wake, 0, FALSE, DUPLICATE_SAME_ACCESS);
}

DesktopBackdrop::ClosedState::~ClosedState()
{
    if (wake)
        CloseHandle(wake);
}

DesktopBackdrop::Starting::Starting(HANDLE frameEvent)
{
    if (frameEvent)
        DuplicateHandle(GetCurrentProcess(), frameEvent, GetCurrentProcess(), &wake, 0, FALSE, DUPLICATE_SAME_ACCESS);
}

DesktopBackdrop::Starting::~Starting()
{
    if (wake)
        CloseHandle(wake);
}

void DesktopBackdrop::CheckCaptureTarget()
{
    if (!session_)
        return;
    const double now = ClockMs();
    if (now < targetCheckMs_)
        return;
    targetCheckMs_ = now + kTargetCheckMs;
    const HWND skip = now < failedWorkerUntilMs_ ? failedWorker_ : nullptr;
    const DesktopBackdropTarget want = ResolveDesktopBackdropTarget(skip);
    if (!want.hwnd || want.hwnd == desktop_)
        return;
    Log(L"render: widgets' backdrop target changed to %s; switching capture", want.isProgman ? L"Progman" : L"WorkerW");
    StopCapture();
    retryMs_ = 0;
    consecutiveProgmanFailures_ = 0;
    lastLoggedFail_ = {};
}

void DesktopBackdrop::RunCaptureStart(const std::shared_ptr<Starting>& start, const wgd::Direct3D11::IDirect3DDevice& device)
{
    ApartmentGuard apartment;
    Starting s;
    try {
        auto interop = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        winrt::check_hresult(interop->CreateForWindow(start->desktop, winrt::guid_of<wgc::GraphicsCaptureItem>(), winrt::put_abi(s.item)));
        start->failedStep = L"Size";
        s.size = s.item.Size();
        if (s.size.Width <= 0 || s.size.Height <= 0) {
            s.error = E_INVALIDARG;
        } else if (!start->stop.load(std::memory_order_acquire)) {
            start->failedStep = L"FramePool";
            s.pool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(device, wgd::DirectXPixelFormat::B8G8R8A8UIntNormalized, 1, s.size);
            s.pool.FrameArrived([start](auto&&, auto&&) {
                if (!start->stop.load(std::memory_order_acquire) && start->wake)
                    SetEvent(start->wake);
            });
            start->failedStep = L"CreateCaptureSession";
            s.session = s.pool.CreateCaptureSession(s.item);
            start->failedStep = L"IsCursorCaptureEnabled";
            s.session.IsCursorCaptureEnabled(false);
            try {
                s.session.IsBorderRequired(false);
            } catch (const winrt::hresult_error& e) {
                Log(L"render: the desktop capture keeps its border (0x%08X)", static_cast<unsigned>(e.code()));
            }
            if (!start->stop.load(std::memory_order_acquire)) {
                start->failedStep = L"StartCapture";
                s.session.StartCapture();
                s.ok = true;
            }
        }
    } catch (const winrt::hresult_error& e) {
        s.error = e.code();
    }
    winrt::Windows::Graphics::Capture::GraphicsCaptureItem closeItem{nullptr};
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool closePool{nullptr};
    winrt::Windows::Graphics::Capture::GraphicsCaptureSession closeSession{nullptr};
    {
        std::lock_guard g(start->lock);
        if (start->abandoned || !s.ok) { // too late or failed: release local WGC objects outside lock
            closeItem = std::move(s.item);
            closeSession = std::move(s.session);
            closePool = std::move(s.pool);
            start->ok = false;
            start->error = s.error;
        } else {
            start->item = std::move(s.item);
            start->pool = std::move(s.pool);
            start->session = std::move(s.session);
            start->size = s.size;
            start->ok = true;
            start->error = S_OK;
        }
        start->done = true;
    }
    CloseWgcObjects(closeItem, closePool, closeSession);
    if (start->wake)
        SetEvent(start->wake); // the render thread looks again
}

bool DesktopBackdrop::StartCapture()
{
    ReclaimRetired();
    if (!starting_) {
        const double now = ClockMs();
        const HWND skip = now < failedWorkerUntilMs_ ? failedWorker_ : nullptr;
        const DesktopBackdropTarget target = ResolveDesktopBackdropTarget(skip);
        if (!target.hwnd) {
            retryMs_ = now + kRetryMs;
            return false;
        }
        auto start = std::make_shared<Starting>(frameEvent_);
        start->desktop = target.hwnd;
        start->isProgman = target.isProgman;
        if (!SubmitThreadpoolTask([start, device = device_] { RunCaptureStart(start, device); })) {
            retryMs_ = now + kRetryMs;
            return false;
        }
        starting_ = start;
        startingSince_ = now;
        return false;
    }
    std::shared_ptr<Starting> start = starting_;
    bool isDone = false;
    bool timedOut = false;
    {
        std::lock_guard g(start->lock);
        isDone = start->done;
        if (!isDone && ClockMs() - startingSince_ > 5000) {
            start->abandoned = true;
            start->stop.store(true, std::memory_order_release);
            timedOut = true;
        }
    }
    if (!isDone) {
        if (timedOut) {
            const double now = ClockMs();
            starting_.reset();
            if (!start->isProgman) {
                failedWorker_ = start->desktop;
                failedWorkerUntilMs_ = now + kFailedWorkerBackoffMs;
                Log(L"render: live-wallpaper WorkerW capture did not start in 5 s; falling back to Progman");
            } else {
                Log(L"render: the desktop window's capture did not start in 5 s; widgets use the wallpaper");
                retryMs_ = now + 300000.0; // not every few seconds: it may never start on this system
            }
        }
        return false;
    }
    starting_.reset();
    if (!start->ok) {
        const double now = ClockMs();
        const bool isDuplicate = lastLoggedFail_.desktop == start->desktop && lastLoggedFail_.error == start->error;
        lastLoggedFail_ = {start->desktop, start->error};
        if (!start->isProgman) {
            failedWorker_ = start->desktop;
            failedWorkerUntilMs_ = now + kFailedWorkerBackoffMs;
            if (!isDuplicate)
                Log(L"render: live-wallpaper WorkerW cannot be captured (0x%08X at %s); falling back to Progman", static_cast<unsigned>(start->error),
                    start->failedStep);
        } else {
            consecutiveProgmanFailures_ = std::min(consecutiveProgmanFailures_ + 1, 100);
            retryMs_ = now + ComputeDesktopBackdropRetryDelayMs(consecutiveProgmanFailures_);
            if (!isDuplicate)
                Log(L"render: the desktop window cannot be captured (0x%08X at %s); widgets use the wallpaper", static_cast<unsigned>(start->error),
                    start->failedStep);
        }
        return false;
    }
    lastLoggedFail_ = {};
    desktop_ = start->desktop;
    captureStartedAtMs_ = ClockMs();
    item_ = std::move(start->item);
    pool_ = std::move(start->pool);
    session_ = std::move(start->session);
    size_ = start->size;
    targetCheckMs_ = ClockMs() + kTargetCheckMs;
    closedState_ = std::make_shared<ClosedState>(frameEvent_);
    closedRevoker_ = item_.Closed(winrt::auto_revoke, [state = closedState_](auto&&, auto&&) {
        state->closed.store(true, std::memory_order_release);
        if (state->wake)
            SetEvent(state->wake);
    });
    Log(L"render: widgets' backdrop: %s, %dx%d", start->isProgman ? L"Progman" : L"WorkerW", size_.Width, size_.Height);
    return true;
}

void DesktopBackdrop::StopCapture()
{
    if (starting_) { // still starting: dropped when it is done, or release adopted WGC objects outside lock
        starting_->stop.store(true, std::memory_order_release);
        wgc::GraphicsCaptureItem abandonItem{nullptr};
        wgc::Direct3D11CaptureFramePool abandonPool{nullptr};
        wgc::GraphicsCaptureSession abandonSession{nullptr};
        {
            std::lock_guard g(starting_->lock);
            starting_->abandoned = true;
            abandonItem = std::move(starting_->item);
            abandonSession = std::move(starting_->session);
            abandonPool = std::move(starting_->pool); // its handler holds `starting_`
        }
        RetireCaptureObjects(std::move(abandonItem), std::move(abandonPool), std::move(abandonSession));
        starting_.reset();
    }
    desktop_ = nullptr;
    closedRevoker_.revoke();
    closedState_.reset();
    RetireCaptureObjects(std::move(item_), std::move(pool_), std::move(session_));
}

void DesktopBackdrop::Store(ID3D11Texture2D* frame)
{
    D3D11_TEXTURE2D_DESC have{};
    const UINT w = UINT(size_.Width), h = UINT(size_.Height);
    if (texture_)
        texture_->GetDesc(&have);
    if (!texture_ || have.Width != w || have.Height != h) {
        texture_ = nullptr;
        D3D11_TEXTURE2D_DESC d{w, h, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, 0, 0, 0};
        if (FAILED(gpu_.device->CreateTexture2D(&d, nullptr, texture_.put())))
            return;
    }
    gpu_.context->CopyResource(texture_.get(), frame);
    ++version_;
}

void DesktopBackdrop::ReclaimRetired()
{
    std::erase_if(retired_, [](const std::shared_ptr<Wallpaper>& state) {
        return state->finished.load(std::memory_order_acquire) || (state->done && WaitForSingleObject(state->done, 0) == WAIT_OBJECT_0);
    });
}

} // namespace atrium
