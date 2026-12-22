// The backdrop of the desktop widgets (D35, D38): the desktop itself, never
// the windows above it. Two ways:
//  - "desktop": Windows.Graphics.Capture of Explorer's desktop window
//    (Progman on Windows 11 24H2+, or the live-wallpaper WorkerW behind
//    SHELLDLL_DefView on Windows 10 / 11 23H2 when present). A window capture
//    holds the window's own content even where other windows cover it; frames
//    come only when the desktop changes (a new wallpaper, a slideshow), so the
//    widgets' glass is drawn again only then;
//  - "wallpaper" (the setting widgetBackdrop, and the fallback): the
//    wallpaper files laid out as Windows lays them out (IDesktopWallpaper:
//    fill, fit, stretch, tile, centre, span; the background colour), composed
//    on a worker thread and checked again every few seconds. No capture runs.
// Render thread only, except the worker.
#pragma once

#include "capture.h"
#include "gpu.h"

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace atrium {

// Backoff delay (ms) for repeated Progman WGC capture failures: 2 s -> 10 s -> 60 s -> 300 s cap.
inline double ComputeDesktopBackdropRetryDelayMs(int consecutiveFailures)
{
    if (consecutiveFailures <= 1)
        return 2000.0;
    if (consecutiveFailures == 2)
        return 10000.0;
    if (consecutiveFailures == 3)
        return 60000.0;
    return 300000.0;
}

class DesktopBackdrop {
public:
    // `frameEvent` is set when the desktop capture has a new frame.
    DesktopBackdrop(const Gpu& gpu, HANDLE frameEvent);
    ~DesktopBackdrop();
    DesktopBackdrop(const DesktopBackdrop&) = delete;
    DesktopBackdrop& operator=(const DesktopBackdrop&) = delete;

    // "desktop", "wallpaper" or "off" (no widgets: nothing runs); takes the
    // newest frame or picture. Cheap when nothing changed.
    void Update(const std::wstring& mode);
    // Pauses or resumes active WGC/wallpaper capture while preserving any cached texture.
    void SetPaused(bool paused);
    bool Paused() const { return paused_; }
    bool Pending() const;
    // The desktop, screen px from Origin(); null until the first frame.
    ID3D11Texture2D* Texture() const { return texture_.get(); }
    POINT Origin() const { return origin_; }
    // Bumped with every new picture.
    unsigned Version() const { return version_; }
    // Whether a picture after `version` changed anything in `area` (screen px). The capture
    // reports where each frame changed (Windows 11 24H2 and later; else the whole desktop), so a
    // widget's glass is not drawn again for a change elsewhere on the desktop.
    bool ChangedSince(unsigned version, const RECT& area) const;

private:
    bool CaptureClosed() const { return closedState_ && closedState_->closed.load(std::memory_order_acquire); }
    void CheckCaptureTarget();
    bool StartCapture(); // adopts a started capture (see Starting); false while none
    void StopCapture();
    void UpdateDesktopMode();
    // Starting the capture can block (it never returned on one system: #66, the bar stayed blank),
    // so it starts on a thread of its own; the render thread adopts it when done, or gives up.
    struct Starting {
        Starting() = default; // the starting thread's own, before it hands over
        explicit Starting(HANDLE frameEvent);
        Starting(const Starting&) = delete;
        Starting& operator=(const Starting&) = delete;
        ~Starting();
        HANDLE wake = nullptr; // the frame event, its own copy: the bar may close its handle before the thread ends
        std::atomic<bool> stop{false};
        std::mutex lock;
        bool done = false, ok = false, abandoned = false, isProgman = true;
        HRESULT error = S_OK;
        const wchar_t* failedStep = L"CreateForWindow"; // read only after done
        HWND desktop = nullptr;
        winrt::Windows::Graphics::Capture::GraphicsCaptureItem item{nullptr};
        winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool pool{nullptr};
        winrt::Windows::Graphics::Capture::GraphicsCaptureSession session{nullptr};
        winrt::Windows::Graphics::SizeInt32 size{};
    };
    static void RunCaptureStart(const std::shared_ptr<Starting>& start, const winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice& device);
    std::shared_ptr<Starting> starting_;
    double startingSince_ = 0;
    void StartWallpaper();
    void StopWallpaper();
    void Store(ID3D11Texture2D* frame);

    const Gpu& gpu_;
    HANDLE frameEvent_;
    std::wstring mode_;
    bool paused_ = false;
    winrt::com_ptr<ID3D11Texture2D> texture_;
    POINT origin_{};
    unsigned version_ = 0;
    struct Change {
        unsigned version;
        RECT rect; // screen px
    };
    std::vector<Change> changes_; // the last few pictures' changed areas, oldest first
    void Changed(const RECT& rect); // records the picture just stored as version_

    // The desktop window's capture.
    HWND desktop_ = nullptr;
    double captureStartedAtMs_ = 0;
    double retryMs_ = 0; // when to try the capture again (Explorer restarting)
    double targetCheckMs_ = 0;
    HWND failedWorker_ = nullptr;
    double failedWorkerUntilMs_ = 0;
    int consecutiveProgmanFailures_ = 0;
    struct LoggedCaptureFailure {
        HWND desktop = nullptr;
        HRESULT error = S_OK;
    };
    LoggedCaptureFailure lastLoggedFail_{};
    winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice device_{nullptr};
    winrt::Windows::Graphics::Capture::GraphicsCaptureItem item_{nullptr};
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool pool_{nullptr};
    winrt::Windows::Graphics::Capture::GraphicsCaptureSession session_{nullptr};
    winrt::Windows::Graphics::SizeInt32 size_{};
    struct ClosedState {
        explicit ClosedState(HANDLE frameEvent);
        ClosedState(const ClosedState&) = delete;
        ClosedState& operator=(const ClosedState&) = delete;
        ~ClosedState();
        std::atomic<bool> closed{false};
        HANDLE wake = nullptr;
    };
    std::shared_ptr<ClosedState> closedState_;
    winrt::Windows::Graphics::Capture::GraphicsCaptureItem::Closed_revoker closedRevoker_;

    // The wallpaper, composed by the worker (BGRA, premultiplied, opaque).
    struct Picture {
        int width = 0, height = 0;
        POINT origin{};
        std::vector<uint8_t> pixels;
    };
    // Shared with the worker: it asks Explorer, which may not answer, so the render thread
    // retires it without waiting and joins it once finished.
    struct Wallpaper {
        explicit Wallpaper(HANDLE frameEvent);
        Wallpaper(const Wallpaper&) = delete;
        Wallpaper& operator=(const Wallpaper&) = delete;
        ~Wallpaper();
        HANDLE stop = nullptr, done = nullptr, wake = nullptr; // wake: the frame event, its own copy
        std::atomic<bool> finished{false};
        std::mutex lock;
        std::unique_ptr<Picture> picture; // new, not yet taken
    };
    void ReclaimRetired();
    std::unique_ptr<Picture> TakePicture(); // the worker's newest, if there is one
    void UploadWallpaperPicture(std::unique_ptr<Picture> pic);
    static void WallpaperLoop(Wallpaper& work); // worker
    std::shared_ptr<Wallpaper> wallpaper_;
    std::vector<std::shared_ptr<Wallpaper>> retired_;
};

// The glass's backdrop in remote-control mode (setting remoteVisible): captures Explorer's
// desktop window (or the static wallpaper when chosen), never reading screen pixels, so
// Atrium's windows may show in every capture, a remote-control app's Desktop Duplication included.
class WallpaperCapture : public BackdropSource {
public:
    WallpaperCapture(const Gpu& gpu, HMONITOR monitor, HANDLE frameEvent, const std::wstring& mode = L"desktop")
        : gpu_(gpu),
          monitor_(monitor),
          mode_(mode == L"wallpaper" ? L"wallpaper" : L"desktop"),
          wallpaper_(gpu, frameEvent)
    {
    }
    ID3D11Texture2D* Acquire() override;
    void Release() override {}
    ID3D11Texture2D* Again() override { return hasTexture_ ? texture_.get() : nullptr; }
    bool CanReplay() const override { return true; }
    bool KeepsOwnWindowsOut() const override { return true; }
    void SetPaused(bool paused) override;

private:
    const Gpu& gpu_;
    HMONITOR monitor_;
    std::wstring mode_;
    bool paused_ = false;
    DesktopBackdrop wallpaper_;
    unsigned version_ = 0;
    bool hasTexture_ = false;
    winrt::com_ptr<ID3D11Texture2D> texture_; // the monitor's part of the picture
};

} // namespace atrium
