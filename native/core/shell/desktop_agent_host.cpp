#include "shell/desktop_agent_host.h"

#include "log.h"
#include "settings.h"
#include "shell/desktop_agent_ipc.h"
#include "shell/pipe_io.h"
#include "shell/process_integrity.h"
#include "shell/tray_host.h"
#include "win32_path.h"

#include <ole2.h>
#include <shellapi.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/base.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

namespace atrium {

namespace {

constexpr wchar_t kHostWindowClass[] = L"AtriumDesktopAgentHost";
constexpr wchar_t kOverlayWindowClass[] = L"AtriumDesktopAgentDropOverlay";
constexpr UINT kMsgTrayNotify = WM_APP + 1;
constexpr UINT kMsgTraySnapshot = WM_APP + 2;
constexpr UINT kMsgTrayYield = WM_APP + 3;
constexpr UINT kMsgRunTasks = WM_APP + 4;
constexpr UINT kMsgDropPollStart = WM_APP + 5;
constexpr UINT_PTR kDropPollTimerId = 1;
constexpr UINT kDropPollMs = 25;
constexpr UINT_PTR kWatchdogTimerId = 2;
constexpr UINT kWatchdogMs = 1000;
constexpr DWORD kDragOverTimeoutMs = 300;
constexpr DWORD kDropEventTimeoutMs = 500;
constexpr DWORD kTrayEventTimeoutMs = 1500;
constexpr size_t kSnapshotRawPixelBudget = 1300 * 1024;

std::mutex g_dropHookMutex;
std::map<DWORD, HWND> g_dropHookApps;

LRESULT CALLBACK DropMouseHookProc(int code, WPARAM wp, LPARAM lp)
{
    if (code >= 0 && (wp == WM_LBUTTONDOWN || wp == WM_RBUTTONDOWN)) {
        HWND hwnd = nullptr;
        {
            std::lock_guard lock(g_dropHookMutex);
            if (const auto it = g_dropHookApps.find(GetCurrentThreadId()); it != g_dropHookApps.end())
                hwnd = it->second;
        }
        if (hwnd)
            PostMessageW(hwnd, kMsgDropPollStart, 0, 0);
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

struct AgentDropTarget;

struct DropOverlay {
    uint64_t id = 0;
    RECT rect{};
    HWND hwnd = nullptr;
    winrt::com_ptr<AgentDropTarget> target;
    bool transparent = true;
};

struct StaTaskState {
    enum class Status { Queued, Running, Completed, Cancelled };
    std::mutex mu;
    Status status = Status::Queued;
    AgentCommandMessage cmd;
    AgentCommandReply reply;
    winrt::handle done{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
};

struct DequeuedEvtPush {
    AgentEventMessage msg;
    bool deferred = false;
    uint64_t cacheEpochUsed = 0;
    std::string preSerializedPayload;
    bool tryIdleReconnect = false;
};

class DesktopAgentHostApp {
public:
    DesktopAgentHostApp(DWORD corePid, uint64_t generation, HINSTANCE instance, DesktopAgentHostOptions options);
    ~DesktopAgentHostApp();
    DesktopAgentHostApp(const DesktopAgentHostApp&) = delete;
    DesktopAgentHostApp& operator=(const DesktopAgentHostApp&) = delete;

    int Run();
    AgentDragOverResult QueryDragOver(POINT pt)
    {
        AgentEventReply reply;
        return SendEvent({.type = AgentEventType::DragOver, .pt = pt}, reply, kDragOverTimeoutMs) ? AgentDragOverResult{reply.allow, std::move(reply.key)} :
                                                                                                    AgentDragOverResult{};
    }
    void NotifyDragLeave(uint64_t barId)
    {
        SetOverlayTransparentById(barId, true);
        QueueDragLeavePush();
    }
    void EnsureDropPollActive()
    {
        if (!overlays_.empty())
            SetDropTimer(true);
    }
    bool NotifyDropFiles(uint64_t barId, const std::wstring& key, const std::vector<std::wstring>& paths)
    {
        SetOverlayTransparentById(barId, true);
        if (!IsValidAgentDropPayload(key, paths))
            return false;
        AgentEventReply reply;
        return SendEvent({.type = AgentEventType::Drop, .key = key, .paths = paths}, reply, kDropEventTimeoutMs) && reply.ok && reply.allow;
    }

private:
    bool IsCorePeer(HANDLE pipe, bool isServerSide, const wchar_t* channel) const
    {
        AgentPeerIdentity peer;
        if (!VerifyNamedPipePeerProcess(pipe, isServerSide, expectedImagePath_, false, peer) || peer.pid != corePid_ ||
            CompareFileTime(&peer.creationTime, &coreCreationTime_) != 0) {
            Log(L"desktop agent: rejected %s peer pid=%lu (expected core=%lu)", channel, peer.pid, corePid_);
            return false;
        }
        return true;
    }
    bool VerifyCoreProcessIdentity()
    {
        expectedImagePath_ = ModulePath();
        coreProc_.attach(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, corePid_));
        FILETIME ex{}, k{}, u{};
        if (expectedImagePath_.empty() || !coreProc_ || !GetProcessTimes(coreProc_.get(), &coreCreationTime_, &ex, &k, &u))
            return false;
        const std::wstring coreExe = ProcessImagePath(coreProc_.get());
        const auto& self = SelfSecurityContext();
        if (coreExe.empty() || FoldCase(coreExe) != FoldCase(expectedImagePath_) || !self.valid)
            return false;
        DWORD secErr = 0, coreSession = 0;
        const ProcessSecurityContext coreSec = QueryProcessSecurityContext(coreProc_.get(), &secErr);
        if (coreSec.valid)
            return _wcsicmp(coreSec.userSid.c_str(), self.userSid.c_str()) == 0 && coreSec.sessionId == self.sessionId;
        return secErr == ERROR_ACCESS_DENIED && ProcessIdToSessionId(corePid_, &coreSession) && coreSession == self.sessionId;
    }
    bool InitWindows()
    {
        WNDCLASSEXW hc{.cbSize = sizeof(hc), .lpfnWndProc = HostWndProc, .hInstance = instance_, .lpszClassName = kHostWindowClass};
        WNDCLASSEXW oc{.cbSize = sizeof(oc), .lpfnWndProc = OverlayWndProc, .hInstance = instance_, .lpszClassName = kOverlayWindowClass};
        RegisterClassExW(&hc);
        RegisterClassExW(&oc);
        hostHwnd_ = CreateWindowExW(0, kHostWindowClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, instance_, this);
        if (!hostHwnd_) {
            Log(L"desktop agent: CreateWindowExW host failed (%lu)", GetLastError());
            return false;
        }
        SetTimer(hostHwnd_, kWatchdogTimerId, kWatchdogMs, nullptr);
        return true;
    }
    void SetQuitFlagAndNotify()
    {
        {
            std::lock_guard lock(evtPushMutex_);
            quitRequested_ = true;
        }
        evtPushCv_.notify_all();
        if (quitEvent_)
            SetEvent(quitEvent_.get());
    }
    void Cleanup();
    void CmdServerLoop();
    bool ServeCmdPipe(HANDLE pipe);
    AgentCommandReply HandleCommand(const AgentCommandMessage& cmd)
    {
        if (cmd.type == AgentCommandType::Ping)
            return {.ok = true, .pid = GetCurrentProcessId(), .generation = generation_};
        return cmd.type == AgentCommandType::Quit ? AgentCommandReply{.ok = true} : PostStaCommand(cmd);
    }
    AgentCommandReply PostStaCommand(const AgentCommandMessage& cmd);
    AgentCommandReply ExecuteStaCommand(const AgentCommandMessage& cmd);
    void DrainStaTasks();
    std::optional<DequeuedEvtPush> WaitAndDequeueEvtPush(DWORD resyncBackoffMs);
    void EvtPushLoop();
    void HandleIdleEvtReconnect(DWORD& resyncBackoffMs);
    void RecordSentSnapshotAck(uint64_t cacheEpochUsed, const AgentEventMessage& msg, bool deferred);
    void ClearPendingSnapshotLocked()
    {
        if (queuedSnapshot_)
            snapshotBusy_ = false;
        queuedSnapshot_.reset();
        snapshotQueueSeq_ = 0;
    }
    void QueueEvtPush(AgentEventMessage msg, bool isSnapshot, bool deferred = false, uint64_t cacheEpoch = 0, std::string payload = {})
    {
        {
            std::lock_guard lock(evtPushMutex_);
            if (isSnapshot) {
                if (snapshotRetryAfterMs_ != 0 && GetTickCount64() < snapshotRetryAfterMs_) {
                    snapshotBusy_ = false;
                    resyncNeeded_ = true;
                    return;
                }
                queuedSnapshot_ = DequeuedEvtPush{std::move(msg), deferred, cacheEpoch, std::move(payload)};
                snapshotQueueSeq_ = ++evtQueueSeq_;
            } else {
                queuedYield_ = std::move(msg);
                pendingYield_ = true;
                yieldQueueSeq_ = ++evtQueueSeq_;
            }
        }
        evtPushCv_.notify_one();
    }
    void QueueDragLeavePush()
    {
        {
            std::lock_guard lock(evtPushMutex_);
            pendingDragLeave_ = true;
            dragLeaveQueueSeq_ = ++evtQueueSeq_;
        }
        evtPushCv_.notify_one();
    }
    bool RequestTraySnapshotResync()
    {
        for (int n = remainingFailSnapshotPostsForTest_.load(); n > 0;)
            if (remainingFailSnapshotPostsForTest_.compare_exchange_weak(n, n - 1))
                return false;
        return hostHwnd_ != nullptr && PostMessageW(hostHwnd_, kMsgTraySnapshot, 0, 0) != FALSE;
    }
    bool EnsureEvtConnectedLocked(DWORD timeoutMs)
    {
        if (evtPipe_ != INVALID_HANDLE_VALUE)
            return true;
        HANDLE pipe = ConnectSameUserPipeClient(options_.evtPipeOverride, timeoutMs, quitEvent_.get());
        if (pipe == INVALID_HANDLE_VALUE) {
            uint64_t sup = 0;
            if (!quitRequested_.load() && evtLogGate_.Allow(GetTickCount64(), sup))
                Log(L"desktop agent: Evt connect failed err=%lu (suppressed=%llu)", GetLastError(), static_cast<unsigned long long>(sup));
            return false;
        }
        if (!IsCorePeer(pipe, false, L"Evt")) {
            CloseHandle(pipe);
            return false;
        }
        evtPipe_ = pipe;
        evtSession_.fetch_add(1);
        return true;
    }
    bool SendSerializedEvent(AgentEventType type, const std::string& payload, AgentEventReply& replyOut, DWORD timeoutMs);
    bool SendEvent(const AgentEventMessage& msg, AgentEventReply& replyOut, DWORD timeoutMs)
    {
        return SendSerializedEvent(msg.type, SerializeAgentEvent(msg), replyOut, timeoutMs);
    }
    void CloseEvtPipeLocked()
    {
        if (evtPipe_ != INVALID_HANDLE_VALUE) {
            CloseHandle(evtPipe_);
            evtPipe_ = INVALID_HANDLE_VALUE;
        }
    }
    bool SetTrayHosting(bool on);
    void ApplyAnchorIfHosted()
    {
        if (hasTrayAnchor_ && trayHost_) {
            trayHost_->SetPlaces(trayAnchor_);
            if (options_.onAnchorAppliedForTest)
                options_.onAnchorAppliedForTest(trayAnchor_);
        }
    }
    void PushTraySnapshot();
    void PushTrayYield()
    {
        AgentEventMessage msg{AgentEventType::TrayYield};
        if (options_.snapshotSourceForTest) {
            std::vector<HostIcon> unused;
            options_.snapshotSourceForTest(unused, msg.yielded, msg.yieldReason);
        } else if (trayHost_) {
            msg.yielded = trayHost_->Yielded();
            msg.yieldReason = trayHost_->YieldReason();
        }
        QueueEvtPush(std::move(msg), false);
    }
    bool SyncDropBars(const std::vector<AgentBarRect>& bars);
    void DestroyAllOverlays();
    void SetOverlayTransparent(DropOverlay& ov, bool transparent)
    {
        if (!ov.hwnd || ov.transparent == transparent)
            return;
        const LONG_PTR ex = GetWindowLongPtrW(ov.hwnd, GWL_EXSTYLE);
        SetWindowLongPtrW(ov.hwnd, GWL_EXSTYLE, transparent ? (ex | WS_EX_TRANSPARENT) : (ex & ~WS_EX_TRANSPARENT));
        SetWindowPos(ov.hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        ov.transparent = transparent;
    }
    void SetOverlayTransparentById(uint64_t barId, bool transparent)
    {
        if (const auto it = overlays_.find(barId); it != overlays_.end())
            SetOverlayTransparent(it->second, transparent);
    }
    void DestroyOverlay(DropOverlay& ov)
    {
        if (ov.hwnd) {
            RevokeDragDrop(ov.hwnd);
            DestroyWindow(ov.hwnd);
            ov.hwnd = nullptr;
        }
    }
    void RequestQuit()
    {
        SetQuitFlagAndNotify();
        if (hostHwnd_)
            PostMessageW(hostHwnd_, WM_CLOSE, 0, 0);
    }
    void SetDropTimer(bool active)
    {
        if (!hostHwnd_ || dropTimerActive_ == active)
            return;
        dropTimerActive_ = active;
        if (active)
            SetTimer(hostHwnd_, kDropPollTimerId, kDropPollMs, nullptr);
        else
            KillTimer(hostHwnd_, kDropPollTimerId);
    }
    void SyncDropHook(bool needHook)
    {
        if (needHook == (dropMouseHook_ != nullptr))
            return;
        const DWORD tid = GetCurrentThreadId();
        if (needHook) {
            if (!hostHwnd_)
                return;
            {
                std::lock_guard lock(g_dropHookMutex);
                g_dropHookApps[tid] = hostHwnd_;
            }
            dropMouseHook_ = SetWindowsHookExW(WH_MOUSE_LL, DropMouseHookProc, GetModuleHandleW(nullptr), 0);
            if (!dropMouseHook_) {
                std::lock_guard lock(g_dropHookMutex);
                g_dropHookApps.erase(tid);
            }
        } else {
            UnhookWindowsHookEx(dropMouseHook_);
            dropMouseHook_ = nullptr;
            std::lock_guard lock(g_dropHookMutex);
            g_dropHookApps.erase(tid);
        }
    }
    void OnDropPollTimer();
    void OnWatchdogTimer()
    {
        const std::wstring dir = (generation_ != 0) ? DataDirectory() : std::wstring{};
        const uint64_t active = !dir.empty() ? ParseInstanceGenerationText(TrimAsciiWhitespace(ReadTextFile(dir + L"\\instance.gen"))) : 0;
        if (active != 0 && active > generation_) {
            Log(L"desktop agent: generation rotated (%llu -> %llu); exiting", static_cast<unsigned long long>(generation_),
                static_cast<unsigned long long>(active));
            RequestQuit();
        }
    }

    static LRESULT CALLBACK HostWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
    {
        if (msg == WM_NCCREATE) {
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<const CREATESTRUCTW*>(lp)->lpCreateParams));
            return TRUE;
        }
        auto* self = reinterpret_cast<DesktopAgentHostApp*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!self)
            return DefWindowProcW(hwnd, msg, wp, lp);
        switch (msg) {
        case kMsgRunTasks: self->DrainStaTasks(); return 0;
        case kMsgTraySnapshot: self->PushTraySnapshot(); return 0;
        case kMsgTrayYield: self->PushTrayYield(); return 0;
        case kMsgDropPollStart:
            self->SetDropTimer(true);
            self->OnDropPollTimer();
            return 0;
        case WM_TIMER:
            if (wp == kDropPollTimerId)
                self->OnDropPollTimer();
            else if (wp == kWatchdogTimerId)
                self->OnWatchdogTimer();
            return 0;
        case WM_CLOSE:
            self->SetQuitFlagAndNotify();
            PostQuitMessage(0);
            return 0;
        default: return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }
    static LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
    {
        if (msg == WM_MOUSEACTIVATE || msg == WM_ERASEBKGND)
            return msg == WM_MOUSEACTIVATE ? MA_NOACTIVATE : 1;
        return (msg == WM_NCHITTEST) ? (((GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TRANSPARENT) != 0) ? HTTRANSPARENT : HTCLIENT) :
                                       DefWindowProcW(hwnd, msg, wp, lp);
    }

    DWORD corePid_ = 0;
    uint64_t generation_ = 0;
    HINSTANCE instance_ = nullptr;
    DesktopAgentHostOptions options_;
    std::wstring expectedImagePath_;
    FILETIME coreCreationTime_{};
    winrt::handle quitEvent_, coreProc_;
    HWND hostHwnd_ = nullptr;
    std::atomic_bool quitRequested_{false};
    std::unique_ptr<TrayHost> trayHost_;
    RECT trayAnchor_{};
    std::mutex imageVersionsMutex_, taskMutex_, evtPipeMutex_, evtPushMutex_;
    TraySnapshotAckState snapshotAckState_;
    std::atomic<uint64_t> trayCacheEpoch_{1}, evtSession_{0};
    std::map<uint64_t, DropOverlay> overlays_;
    bool hasTrayAnchor_ = false, dropTimerActive_ = false, prevButtonDown_ = false, buttonPressedInsideOverlay_ = false, snapshotBusy_ = false;
    std::deque<std::shared_ptr<StaTaskState>> taskQueue_;
    HANDLE evtPipe_ = INVALID_HANDLE_VALUE;
    RateLimitedLogGate evtLogGate_{5000};
    std::condition_variable evtPushCv_;
    bool pendingYield_ = false, pendingDragLeave_ = false, resyncNeeded_ = false, resyncInFlight_ = false;
    ULONGLONG snapshotRetryAfterMs_ = 0;
    std::atomic<int> remainingFailSnapshotPostsForTest_{0};
    std::optional<DequeuedEvtPush> queuedSnapshot_;
    AgentEventMessage queuedYield_;
    uint64_t evtQueueSeq_ = 0, snapshotQueueSeq_ = 0, yieldQueueSeq_ = 0, dragLeaveQueueSeq_ = 0;
    HHOOK dropMouseHook_ = nullptr;
    std::thread cmdThread_, evtPushThread_;
};

// OLE IDropTarget implementation for desktop agent drop-bar overlay windows.
struct AgentDropTarget : winrt::implements<AgentDropTarget, IDropTarget> {
    DesktopAgentHostApp* app = nullptr;
    uint64_t barId = 0;
    bool hasFiles = false;
    bool inDrag = false;
    std::wstring lastKey;

    AgentDropTarget(DesktopAgentHostApp* owner, uint64_t id) : app(owner), barId(id) {}
    void ResetDrag()
    {
        hasFiles = false;
        inDrag = false;
        lastKey.clear();
    }
    void EvalEffect(POINTL pt, DWORD* effect)
    {
        const AgentDragOverResult res = (hasFiles && app) ? app->QueryDragOver(POINT{pt.x, pt.y}) : AgentDragOverResult{};
        lastKey = res.key;
        *effect = (hasFiles && res.allow && !res.key.empty()) ? DROPEFFECT_COPY : DROPEFFECT_NONE;
    }
    HRESULT __stdcall DragEnter(IDataObject* data, DWORD, POINTL pt, DWORD* effect) override
    {
        if (!effect)
            return E_INVALIDARG;
        FORMATETC fe{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        hasFiles = data && data->QueryGetData(&fe) == S_OK;
        inDrag = true;
        if (app)
            app->EnsureDropPollActive();
        EvalEffect(pt, effect);
        return S_OK;
    }
    HRESULT __stdcall DragOver(DWORD, POINTL pt, DWORD* effect) override
    {
        if (!effect)
            return E_INVALIDARG;
        EvalEffect(pt, effect);
        return S_OK;
    }
    HRESULT __stdcall DragLeave() override
    {
        ResetDrag();
        if (app)
            app->NotifyDragLeave(barId);
        return S_OK;
    }
    HRESULT __stdcall Drop(IDataObject* data, DWORD, POINTL pt, DWORD* effect) override
    {
        if (!effect)
            return E_INVALIDARG;
        auto reject = [&] {
            *effect = DROPEFFECT_NONE;
            return S_OK;
        };
        const bool files = hasFiles;
        ResetDrag();
        if (!app)
            return reject();
        const AgentDragOverResult res = files ? app->QueryDragOver(POINT{pt.x, pt.y}) : AgentDragOverResult{};
        app->NotifyDragLeave(barId);
        FORMATETC fe{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        STGMEDIUM sm{};
        if (!files || !res.allow || res.key.empty() || !data || FAILED(data->GetData(&fe, &sm)))
            return reject();
        std::vector<std::wstring> paths;
        if (auto* drop = static_cast<HDROP>(GlobalLock(sm.hGlobal))) {
            const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
            for (UINT i = 0; i < count && paths.size() < kMaxAgentDropPaths; ++i) {
                const UINT len = DragQueryFileW(drop, i, nullptr, 0);
                if (len == 0 || len > kMaxAgentPathLength)
                    continue;
                std::wstring path(len + 1, L'\0');
                if (const UINT copied = DragQueryFileW(drop, i, path.data(), static_cast<UINT>(path.size())); copied > 0 && copied <= kMaxAgentPathLength) {
                    path.resize(copied);
                    paths.push_back(std::move(path));
                }
            }
            GlobalUnlock(sm.hGlobal);
        }
        ReleaseStgMedium(&sm);
        if (paths.empty())
            return reject();
        *effect = app->NotifyDropFiles(barId, res.key, paths) ? DROPEFFECT_COPY : DROPEFFECT_NONE;
        return S_OK;
    }
};

DesktopAgentHostApp::DesktopAgentHostApp(DWORD corePid, uint64_t generation, HINSTANCE instance, DesktopAgentHostOptions options)
    : corePid_(corePid),
      generation_(generation),
      instance_(instance),
      options_(std::move(options)),
      quitEvent_(CreateEventW(nullptr, TRUE, FALSE, nullptr)),
      remainingFailSnapshotPostsForTest_(options_.failSnapshotPostCountForTest)
{
}

DesktopAgentHostApp::~DesktopAgentHostApp() { Cleanup(); }

void DesktopAgentHostApp::Cleanup()
{
    SetQuitFlagAndNotify();
    if (cmdThread_.joinable())
        cmdThread_.join();
    if (evtPushThread_.joinable())
        evtPushThread_.join();
    DestroyAllOverlays();
    trayHost_.reset();
    if (hostHwnd_) {
        KillTimer(hostHwnd_, kWatchdogTimerId);
        DestroyWindow(hostHwnd_);
        hostHwnd_ = nullptr;
    }
    std::lock_guard lock(evtPipeMutex_);
    CloseEvtPipeLocked();
}

void DesktopAgentHostApp::DestroyAllOverlays()
{
    SetDropTimer(false);
    SyncDropHook(false);
    prevButtonDown_ = false;
    buttonPressedInsideOverlay_ = false;
    for (auto& [id, ov] : overlays_)
        DestroyOverlay(ov);
    overlays_.clear();
}

int DesktopAgentHostApp::Run()
{
    if (!corePid_ || !quitEvent_ || FAILED(OleInitialize(nullptr)))
        return 1;
    int exitCode = 1;
    if (VerifyCoreProcessIdentity() && InitWindows()) {
        exitCode = 0;
        evtPushThread_ = std::thread([this] { EvtPushLoop(); });
        cmdThread_ = std::thread([this] { CmdServerLoop(); });
        if (options_.onReadyForTest)
            options_.onReadyForTest([h = hostHwnd_] { PostMessageW(h, kMsgTraySnapshot, 0, 0); }, [h = hostHwnd_] { PostMessageW(h, kMsgTrayYield, 0, 0); });

        HANDLE waitHandles[3] = {coreProc_.get(), quitEvent_.get(), options_.stopEvent};
        const DWORD handleCount = options_.stopEvent ? 3U : 2U;
        for (bool quit = false; !quit;) {
            const DWORD wait = MsgWaitForMultipleObjects(handleCount, waitHandles, FALSE, INFINITE, QS_ALLINPUT);
            if (wait != WAIT_OBJECT_0 + handleCount) {
                RequestQuit();
                break;
            }
            for (MSG msg{}; PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE);) {
                if (msg.message == WM_QUIT) {
                    quit = true;
                    break;
                }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
    }
    Cleanup();
    OleUninitialize();
    return exitCode;
}

void DesktopAgentHostApp::CmdServerLoop()
{
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    HANDLE pipe = INVALID_HANDLE_VALUE;
    while (!quitRequested_.load() && WaitForSingleObject(quitEvent_.get(), 0) == WAIT_TIMEOUT) {
        if (pipe == INVALID_HANDLE_VALUE) {
            pipe = CreateSameUserNamedPipeServer(options_.cmdPipeOverride);
            if (pipe == INVALID_HANDLE_VALUE) {
                Log(L"desktop agent: CreateSameUserNamedPipeServer failed (%lu)", GetLastError());
                if (WaitForSingleObject(quitEvent_.get(), 500) != WAIT_TIMEOUT)
                    break;
                continue;
            }
        }
        if (!ServeCmdPipe(pipe)) {
            CloseHandle(pipe);
            pipe = INVALID_HANDLE_VALUE;
            if (WaitForSingleObject(quitEvent_.get(), 100) != WAIT_TIMEOUT)
                break;
        }
    }
    if (pipe != INVALID_HANDLE_VALUE)
        CloseHandle(pipe);
    winrt::uninit_apartment();
}

bool DesktopAgentHostApp::ServeCmdPipe(HANDLE pipe)
{
    const winrt::handle event{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    if (!event)
        return false;
    OVERLAPPED ov{.hEvent = event.get()};
    DWORD connErr = 0;
    const PipeConnectResult conn = ConnectPipeOverlapped(pipe, ov, quitEvent_.get(), &connErr);
    if (conn == PipeConnectResult::ClientClosedEarly || conn == PipeConnectResult::Cancelled)
        return true;
    if (conn == PipeConnectResult::Error) {
        Log(L"desktop agent: Cmd ConnectPipeOverlapped failed (%lu)", connErr);
        return false;
    }
    PipeDisconnectGuard disconnectGuard(pipe);
    bool verified = false;
    while (!quitRequested_.load() && WaitForSingleObject(quitEvent_.get(), 0) == WAIT_TIMEOUT) {
        std::string raw;
        bool disconnected = false;
        if (!ReadPipeMessageOverlapped(pipe, ov, quitEvent_.get(), raw, disconnected))
            break;
        if (!verified) {
            if (!IsCorePeer(pipe, true, L"Cmd"))
                break;
            verified = true;
        }
        AgentCommandMessage cmd;
        const AgentCommandReply reply = ValidateAndParseAgentCommand(raw, cmd) ? HandleCommand(cmd) : AgentCommandReply{.error = L"invalid_command"};
        const bool wrote = WritePipeMessageOverlapped(pipe, ov, quitEvent_.get(), SerializeAgentCommandReply(reply));
        if (cmd.type == AgentCommandType::Quit) {
            if (wrote)
                DrainPipeClientOverlapped(pipe, ov, quitEvent_.get(), 250);
            RequestQuit();
            break;
        }
        if (!wrote)
            break;
    }
    return true;
}

AgentCommandReply DesktopAgentHostApp::ExecuteStaCommand(const AgentCommandMessage& cmd)
{
    if (options_.onBeforeStaCommandForTest)
        options_.onBeforeStaCommandForTest(cmd);
    auto statusReply = [](bool ok, const wchar_t* err) { return AgentCommandReply{.ok = ok, .error = ok ? L"" : err}; };
    switch (cmd.type) {
    case AgentCommandType::SetTrayHosting: return statusReply(SetTrayHosting(cmd.hosting), L"tray_host_start_failed");
    case AgentCommandType::SetTrayPlaces:
        hasTrayAnchor_ = true;
        trayAnchor_ = cmd.anchor;
        ApplyAnchorIfHosted();
        return {.ok = true};
    case AgentCommandType::TraySend: {
        if (!trayHost_)
            return {.error = L"tray_host_disabled"};
        trayHost_->Hover(L"", cmd.at);
        AgentCommandReply reply{.ok = true, .sendStatus = trayHost_->Send(cmd.key, cmd.action, cmd.at, cmd.cell)};
        if (reply.sendStatus != HostSendStatus::Sent)
            reply.higherIntegrity =
                std::ranges::any_of(trayHost_->Icons(), [&](const auto& icon) { return icon.key == cmd.key && WindowHasHigherIntegrity(icon.hwnd); });
        return reply;
    }
    case AgentCommandType::TrayHover:
        if (trayHost_)
            trayHost_->Hover(cmd.key, cmd.at, cmd.cell);
        return {.ok = true};
    case AgentCommandType::SyncDropBars: return statusReply(SyncDropBars(cmd.bars), L"overlay_sync_failed");
    default: break;
    }
    return {};
}

AgentCommandReply DesktopAgentHostApp::PostStaCommand(const AgentCommandMessage& cmd)
{
    auto fail = [](const wchar_t* err) { return AgentCommandReply{.error = err}; };
    if (!hostHwnd_ || quitRequested_.load())
        return fail(L"sta_unavailable");
    auto state = std::make_shared<StaTaskState>();
    if (!state->done)
        return fail(L"sta_unavailable");
    state->cmd = cmd;
    {
        std::lock_guard lock(taskMutex_);
        if (quitRequested_.load())
            return fail(L"sta_unavailable");
        taskQueue_.push_back(state);
    }
    if (!PostMessageW(hostHwnd_, kMsgRunTasks, 0, 0)) {
        std::lock_guard lock(taskMutex_);
        std::erase(taskQueue_, state);
        return fail(L"sta_unavailable");
    }
    HANDLE hs[2] = {state->done.get(), quitEvent_.get()};
    const DWORD wait = WaitForMultipleObjects(2, hs, FALSE, options_.staTaskTimeoutMs);
    std::lock_guard taskLock(state->mu);
    if (wait == WAIT_OBJECT_0 && state->status == StaTaskState::Status::Completed)
        return state->reply;
    if (state->status == StaTaskState::Status::Queued)
        state->status = StaTaskState::Status::Cancelled;
    return fail(wait == WAIT_TIMEOUT ? L"sta_timeout" : L"sta_unavailable");
}

void DesktopAgentHostApp::DrainStaTasks()
{
    for (;;) {
        std::shared_ptr<StaTaskState> state;
        {
            std::lock_guard lock(taskMutex_);
            if (taskQueue_.empty())
                return;
            state = std::move(taskQueue_.front());
            taskQueue_.pop_front();
        }
        {
            std::lock_guard taskLock(state->mu);
            if (state->status == StaTaskState::Status::Cancelled)
                continue;
            state->status = StaTaskState::Status::Running;
        }
        AgentCommandReply out = ExecuteStaCommand(state->cmd);
        std::lock_guard taskLock(state->mu);
        state->reply = std::move(out);
        state->status = StaTaskState::Status::Completed;
        if (state->done)
            SetEvent(state->done.get());
    }
}

bool DesktopAgentHostApp::SendSerializedEvent(AgentEventType type, const std::string& payload, AgentEventReply& replyOut, DWORD timeoutMs)
{
    replyOut = {};
    if (payload.empty() || payload.size() > kMaxAgentMessageBytes)
        return false;
    const int maxAttempts = (type == AgentEventType::Drop) ? 1 : 2;
    std::lock_guard lock(evtPipeMutex_);
    for (int attempt = 0; attempt < maxAttempts; ++attempt) {
        if (quitRequested_.load() || !EnsureEvtConnectedLocked(timeoutMs))
            return false;
        replyOut = {};
        std::string rawReply;
        DWORD reqErr = 0;
        if (SendPipeRequestOverlapped(evtPipe_, payload, rawReply, timeoutMs, quitEvent_.get(), nullptr, &reqErr) &&
            ValidateAndParseAgentEventReply(rawReply, replyOut) && replyOut.ok) {
            return true;
        }
        uint64_t sup = 0;
        if (!quitRequested_.load() && evtLogGate_.Allow(GetTickCount64(), sup))
            Log(L"desktop agent: Evt send failed attempt=%d bytes=%zu err=%lu replyErr=%ls (suppressed=%llu)", attempt + 1, payload.size(), reqErr,
                replyOut.error.c_str(), static_cast<unsigned long long>(sup));
        CloseEvtPipeLocked();
    }
    return false;
}

void DesktopAgentHostApp::HandleIdleEvtReconnect(DWORD& resyncBackoffMs)
{
    bool connected = false;
    {
        std::lock_guard pipeLock(evtPipeMutex_);
        connected = EnsureEvtConnectedLocked(500);
    }
    std::lock_guard lock(evtPushMutex_);
    if (connected && (!resyncNeeded_ || RequestTraySnapshotResync())) {
        resyncInFlight_ = resyncNeeded_;
        return;
    }
    ClearPendingSnapshotLocked();
    resyncNeeded_ = true;
    resyncInFlight_ = false;
    resyncBackoffMs = (std::min)(DWORD(2000), resyncBackoffMs * 2);
    snapshotRetryAfterMs_ = GetTickCount64() + resyncBackoffMs;
}

void DesktopAgentHostApp::RecordSentSnapshotAck(uint64_t cacheEpochUsed, const AgentEventMessage& msg, bool deferred)
{
    bool needResend = deferred;
    {
        std::lock_guard lock(imageVersionsMutex_);
        if (cacheEpochUsed == trayCacheEpoch_.load()) {
            snapshotAckState_.RecordAck(cacheEpochUsed, msg.snapshot, true);
            needResend = needResend || snapshotAckState_.HasUnconfirmedWithEmptyPixels(cacheEpochUsed, msg.snapshot);
        } else {
            needResend = true;
        }
    }
    if (!needResend)
        return;
    std::lock_guard lock(evtPushMutex_);
    resyncNeeded_ = true;
    if (RequestTraySnapshotResync()) {
        resyncInFlight_ = true;
    } else {
        ClearPendingSnapshotLocked();
        snapshotRetryAfterMs_ = GetTickCount64() + 250;
    }
}

std::optional<DequeuedEvtPush> DesktopAgentHostApp::WaitAndDequeueEvtPush(DWORD resyncBackoffMs)
{
    std::unique_lock lock(evtPushMutex_);
    for (;;) {
        const ULONGLONG now = GetTickCount64();
        const bool cooling = (snapshotRetryAfterMs_ != 0 && now < snapshotRetryAfterMs_);
        if (quitRequested_.load() || pendingDragLeave_ || pendingYield_ || (queuedSnapshot_.has_value() && !cooling) ||
            (resyncNeeded_ && !resyncInFlight_ && !cooling))
            break;
        if (cooling)
            evtPushCv_.wait_for(lock, std::chrono::milliseconds(snapshotRetryAfterMs_ - now),
                                [&] { return quitRequested_.load() || pendingDragLeave_ || pendingYield_; });
        else if (resyncInFlight_) {
            if (!evtPushCv_.wait_for(lock, std::chrono::milliseconds(resyncBackoffMs),
                                     [&] { return quitRequested_.load() || pendingDragLeave_ || pendingYield_ || queuedSnapshot_.has_value(); }))
                resyncInFlight_ = false;
        } else {
            evtPushCv_.wait(lock, [&] { return quitRequested_.load() || pendingDragLeave_ || pendingYield_ || queuedSnapshot_.has_value() || resyncNeeded_; });
        }
    }
    if (quitRequested_.load())
        return std::nullopt;
    const ULONGLONG now = GetTickCount64();
    const bool snapshotReady = queuedSnapshot_.has_value() && (snapshotRetryAfterMs_ == 0 || now >= snapshotRetryAfterMs_);
    if (pendingDragLeave_ && (!pendingYield_ || dragLeaveQueueSeq_ < yieldQueueSeq_) && (!snapshotReady || dragLeaveQueueSeq_ < snapshotQueueSeq_)) {
        pendingDragLeave_ = false;
        dragLeaveQueueSeq_ = 0;
        return DequeuedEvtPush{.msg = AgentEventMessage{AgentEventType::DragLeave}};
    }
    if (pendingYield_ && (!snapshotReady || yieldQueueSeq_ < snapshotQueueSeq_)) {
        if (queuedSnapshot_.has_value() && snapshotQueueSeq_ < yieldQueueSeq_) {
            ClearPendingSnapshotLocked();
            resyncNeeded_ = true;
        }
        pendingYield_ = false;
        yieldQueueSeq_ = 0;
        return DequeuedEvtPush{.msg = std::move(queuedYield_)};
    }
    if (snapshotReady) {
        DequeuedEvtPush out = std::move(*queuedSnapshot_);
        queuedSnapshot_.reset();
        snapshotQueueSeq_ = 0;
        return out;
    }
    return DequeuedEvtPush{.tryIdleReconnect = resyncNeeded_};
}

void DesktopAgentHostApp::EvtPushLoop()
{
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    DWORD resyncBackoffMs = 250;
    for (bool inSnapshotBackoff = false;;) {
        std::optional<DequeuedEvtPush> item = WaitAndDequeueEvtPush(resyncBackoffMs);
        if (!item)
            break;
        if (item->tryIdleReconnect) {
            HandleIdleEvtReconnect(resyncBackoffMs);
            continue;
        }
        std::string fallbackPayload;
        const std::string& payload = item->preSerializedPayload.empty() ? (fallbackPayload = SerializeAgentEvent(item->msg)) : item->preSerializedPayload;
        AgentEventReply reply;
        const DWORD timeoutMs = item->msg.type == AgentEventType::DragLeave ? kDropEventTimeoutMs : kTrayEventTimeoutMs;
        if (SendSerializedEvent(item->msg.type, payload, reply, timeoutMs) && reply.ok) {
            if (item->msg.type == AgentEventType::TraySnapshot) {
                resyncBackoffMs = 250;
                inSnapshotBackoff = false;
                bool dirtyDuringSend = false;
                {
                    std::lock_guard lock(evtPushMutex_);
                    snapshotBusy_ = false;
                    dirtyDuringSend = resyncNeeded_;
                    resyncNeeded_ = false;
                    resyncInFlight_ = false;
                    snapshotRetryAfterMs_ = 0;
                }
                RecordSentSnapshotAck(item->cacheEpochUsed, item->msg, item->deferred || dirtyDuringSend);
            }
            continue;
        }
        if (item->msg.type == AgentEventType::DragLeave)
            continue;
        std::lock_guard lock(evtPushMutex_);
        if (item->msg.type == AgentEventType::TraySnapshot)
            snapshotBusy_ = false;
        if (queuedSnapshot_.has_value())
            ClearPendingSnapshotLocked();
        if (inSnapshotBackoff)
            resyncBackoffMs = (std::min)(DWORD(2000), resyncBackoffMs * 2);
        inSnapshotBackoff = true;
        resyncNeeded_ = true;
        resyncInFlight_ = false;
        snapshotRetryAfterMs_ = GetTickCount64() + resyncBackoffMs;
    }
    winrt::uninit_apartment();
}

bool DesktopAgentHostApp::SetTrayHosting(bool on)
{
    {
        std::lock_guard lock(imageVersionsMutex_);
        trayCacheEpoch_.fetch_add(1);
        snapshotAckState_.Reset();
    }
    if (on == (trayHost_ != nullptr)) {
        if (on)
            PushTraySnapshot();
        return true;
    }
    if (!on) {
        trayHost_.reset();
        PushTraySnapshot();
        return true;
    }
    auto onYield = [this] {
        if (hostHwnd_)
            PostMessageW(hostHwnd_, kMsgTrayYield, 0, 0);
    };
    auto onIcons = [this] {
        if (hostHwnd_)
            PostMessageW(hostHwnd_, kMsgTraySnapshot, 0, 0);
    };
    trayHost_ =
        options_.failTrayHostStartForTest ? nullptr : std::make_unique<TrayHost>(hostHwnd_, kMsgTrayNotify, 3000, 0, std::move(onYield), std::move(onIcons));
    if (!trayHost_ || !trayHost_->Running()) {
        Log(L"desktop agent: TrayHost failed to start");
        trayHost_.reset();
        return false;
    }
    ApplyAnchorIfHosted();
    PushTraySnapshot();
    return true;
}

void DesktopAgentHostApp::PushTraySnapshot()
{
    const ULONGLONG nowMs = GetTickCount64();
    {
        std::lock_guard lock(evtPushMutex_);
        const bool cooling = (snapshotRetryAfterMs_ != 0 && nowMs < snapshotRetryAfterMs_);
        if (snapshotBusy_ || (!resyncInFlight_ && cooling)) {
            if (cooling)
                ClearPendingSnapshotLocked();
            resyncNeeded_ = true;
            return;
        }
        resyncInFlight_ = false;
        resyncNeeded_ = false;
        snapshotBusy_ = true;
    }
    std::vector<HostIcon> icons;
    bool hasSource = false, yielded = false;
    TrayHostYieldReason yieldReason = TrayHostYieldReason::None;
    if (options_.snapshotSourceForTest) {
        options_.snapshotSourceForTest(icons, yielded, yieldReason);
        hasSource = true;
    } else if (trayHost_) {
        icons = trayHost_->Icons();
        yielded = trayHost_->Yielded();
        yieldReason = trayHost_->YieldReason();
        hasSource = true;
    }
    AgentEventMessage msg{AgentEventType::TraySnapshot};
    bool deferredBitmap = false;
    uint64_t cacheEpoch = trayCacheEpoch_.load();
    std::string serializedPayload;
    if (hasSource) {
        std::lock_guard imgLock(imageVersionsMutex_);
        cacheEpoch = trayCacheEpoch_.load();
        msg = BuildAgentTraySnapshotEvent(icons, yielded, yieldReason, nowMs, cacheEpoch, kSnapshotRawPixelBudget, snapshotAckState_, deferredBitmap,
                                          kMaxAgentMessageBytes, &serializedPayload);
    } else {
        serializedPayload = SerializeAgentEvent(msg);
    }
    QueueEvtPush(std::move(msg), true, deferredBitmap, cacheEpoch, std::move(serializedPayload));
}

bool DesktopAgentHostApp::SyncDropBars(const std::vector<AgentBarRect>& bars)
{
    bool allOk = true;
    std::unordered_set<uint64_t> activeIds;
    const auto showOverlay = [&](HWND h, const RECT& r) {
        return !options_.failOverlayShowForTest &&
               SetWindowPos(h, HWND_TOPMOST, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    };
    for (const auto& bar : bars) {
        if (!bar.visible || IsRectEmpty(&bar.rect) || activeIds.size() >= kMaxAgentDropBars)
            continue;
        activeIds.insert(bar.id);
        if (auto it = overlays_.find(bar.id); it != overlays_.end()) {
            it->second.rect = bar.rect;
            allOk = allOk && showOverlay(it->second.hwnd, bar.rect);
            continue;
        }
        const int w = bar.rect.right - bar.rect.left, h = bar.rect.bottom - bar.rect.top;
        HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_NOREDIRECTIONBITMAP | WS_EX_TRANSPARENT | WS_EX_LAYERED,
                                    kOverlayWindowClass, L"", WS_POPUP, bar.rect.left, bar.rect.top, w, h, nullptr, nullptr, instance_, nullptr);
        if (hwnd && SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA)) {
            auto target = winrt::make_self<AgentDropTarget>(this, bar.id);
            if (!options_.failOverlaySyncForTest && SUCCEEDED(RegisterDragDrop(hwnd, target.get()))) {
                if (showOverlay(hwnd, bar.rect)) {
                    overlays_.emplace(bar.id, DropOverlay{bar.id, bar.rect, hwnd, std::move(target), true});
                    continue;
                }
                RevokeDragDrop(hwnd);
            }
        }
        if (hwnd)
            DestroyWindow(hwnd);
        allOk = false;
    }
    std::erase_if(overlays_, [&](auto& kv) {
        if (activeIds.contains(kv.first))
            return false;
        DestroyOverlay(kv.second);
        return true;
    });
    if (overlays_.empty()) {
        SetDropTimer(false);
        SyncDropHook(false);
    } else {
        SyncDropHook(true);
        const bool buttonDown = (GetAsyncKeyState(VK_LBUTTON) < 0) || (GetAsyncKeyState(VK_RBUTTON) < 0);
        const bool anyInDrag = std::ranges::any_of(overlays_, [](const auto& kv) { return kv.second.target && kv.second.target->inDrag; });
        if (!dropMouseHook_ || buttonDown || anyInDrag)
            SetDropTimer(true);
    }
    return allOk;
}

void DesktopAgentHostApp::OnDropPollTimer()
{
    POINT pt{};
    if (overlays_.empty() || !GetCursorPos(&pt)) {
        SetDropTimer(false);
        return;
    }
    const bool buttonDown = (GetAsyncKeyState(VK_LBUTTON) < 0) || (GetAsyncKeyState(VK_RBUTTON) < 0);
    const bool cursorInAny = std::ranges::any_of(overlays_, [&](const auto& kv) { return PtInRect(&kv.second.rect, pt) != FALSE; });
    buttonPressedInsideOverlay_ = buttonDown && (prevButtonDown_ ? buttonPressedInsideOverlay_ : cursorInAny);
    prevButtonDown_ = buttonDown;
    GUITHREADINFO gui{sizeof(gui)};
    DWORD capturePid = 0;
    if (GetGUIThreadInfo(0, &gui) && gui.hwndCapture)
        GetWindowThreadProcessId(gui.hwndCapture, &capturePid);
    const bool externalDrag = buttonDown && !buttonPressedInsideOverlay_ && (capturePid != corePid_) && (GetCapture() == nullptr);
    bool anyInDrag = false;
    for (auto& [id, ov] : overlays_) {
        const bool cursorIn = PtInRect(&ov.rect, pt) != FALSE;
        if (ov.target && ov.target->inDrag && (!buttonDown || !cursorIn)) {
            ov.target->ResetDrag();
            if (!buttonDown)
                NotifyDragLeave(id);
        }
        if (ov.target && ov.target->inDrag)
            anyInDrag = true;
        SetOverlayTransparent(ov, !(cursorIn && externalDrag));
    }
    if (dropMouseHook_ && !buttonDown && !anyInDrag)
        SetDropTimer(false);
}

} // namespace

int RunDesktopAgentWithOptions(DWORD corePid, uint64_t generation, HINSTANCE instance, const DesktopAgentHostOptions& options)
{
    const DWORD sid = CurrentProcessSessionId();
    DesktopAgentHostOptions resolved = options;
    if (resolved.cmdPipeOverride.empty())
        resolved.cmdPipeOverride = DesktopAgentCommandPipeName(sid, corePid, generation);
    if (resolved.evtPipeOverride.empty())
        resolved.evtPipeOverride = DesktopAgentEventPipeName(sid, corePid, generation);
    return DesktopAgentHostApp(corePid, generation, instance, std::move(resolved)).Run();
}

int RunDesktopAgent(DWORD corePid, uint64_t generation, HINSTANCE instance, const wchar_t* cmdPipeOverride, const wchar_t* evtPipeOverride)
{
    return RunDesktopAgentWithOptions(corePid, generation, instance,
                                      {.cmdPipeOverride = cmdPipeOverride ? cmdPipeOverride : L"", .evtPipeOverride = evtPipeOverride ? evtPipeOverride : L""});
}

} // namespace atrium
