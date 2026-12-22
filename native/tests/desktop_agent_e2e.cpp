#include "settings.h"
#include "shell/desktop_agent_client.h"
#include "shell/desktop_agent_host.h"
#include "shell/desktop_agent_ipc.h"
#include "shell/tray_model.h"
#include "win32_path.h"

#include <gtest/gtest.h>
#include <windows.h>
#include <shellapi.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/base.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace atrium;

namespace {

std::wstring UniquePipe(const wchar_t* tag, uint64_t suffix)
{
    return L"\\\\.\\pipe\\Atrium.DesktopAgent.E2E." + std::wstring(tag) + L"." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(suffix);
}

template<class Pred> bool WaitUntil(Pred&& pred, DWORD timeoutMs = 4000)
{
    for (const ULONGLONG deadline = GetTickCount64() + timeoutMs; GetTickCount64() < deadline;) {
        if (pred())
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    return pred();
}

struct StopThreadGuard {
    HANDLE stopEvent = nullptr;
    std::thread th;
    ~StopThreadGuard() { StopAndJoin(); }
    void StopAndJoin()
    {
        if (stopEvent)
            SetEvent(stopEvent);
        if (th.joinable())
            th.join();
    }
    StopThreadGuard() = default;
    StopThreadGuard(const StopThreadGuard&) = delete;
    StopThreadGuard& operator=(const StopThreadGuard&) = delete;
};

struct EventSetGuard {
    HANDLE event = nullptr;
    explicit EventSetGuard(HANDLE ev = nullptr) : event(ev) {}
    ~EventSetGuard()
    {
        if (event)
            SetEvent(event);
    }
    EventSetGuard(const EventSetGuard&) = delete;
    EventSetGuard& operator=(const EventSetGuard&) = delete;
};

struct TrayAgentResetGuard {
    TrayModel* model = nullptr;
    explicit TrayAgentResetGuard(TrayModel* m) : model(m) {}
    ~TrayAgentResetGuard()
    {
        if (model)
            model->SetDesktopAgent(nullptr);
    }
    TrayAgentResetGuard(const TrayAgentResetGuard&) = delete;
    TrayAgentResetGuard& operator=(const TrayAgentResetGuard&) = delete;
};

struct ChildProcsGuard {
    std::mutex mu;
    std::vector<winrt::handle> procs;
    bool terminateFirst = false;

    explicit ChildProcsGuard(bool termFirst = false) : terminateFirst(termFirst) {}
    ~ChildProcsGuard() { Cleanup(); }
    void Add(winrt::handle proc)
    {
        std::lock_guard lock(mu);
        procs.push_back(std::move(proc));
    }
    void Cleanup()
    {
        std::vector<winrt::handle> local;
        {
            std::lock_guard lock(mu);
            local.swap(procs);
        }
        for (auto& proc : local) {
            if (!proc)
                continue;
            if (terminateFirst || WaitForSingleObject(proc.get(), 1500) != WAIT_OBJECT_0) {
                TerminateProcess(proc.get(), 1);
                WaitForSingleObject(proc.get(), 1500);
            }
        }
    }
    ChildProcsGuard(const ChildProcsGuard&) = delete;
    ChildProcsGuard& operator=(const ChildProcsGuard&) = delete;
};

int CountOverlayWindowsForPid(DWORD pid, const RECT* expectedVisibleRect = nullptr, bool* clickThroughOkOut = nullptr, HWND* overlayHwndOut = nullptr)
{
    struct Query {
        DWORD pid = 0;
        const RECT* expectedRect = nullptr;
        int count = 0;
        bool clickThroughOk = true;
        HWND overlayHwnd = nullptr;
    } query{pid, expectedVisibleRect, 0, true, nullptr};

    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            auto* q = reinterpret_cast<Query*>(lp);
            DWORD wpid = 0;
            GetWindowThreadProcessId(hwnd, &wpid);
            if (wpid != q->pid)
                return TRUE;
            wchar_t cls[64]{};
            if (GetClassNameW(hwnd, cls, 64) == 0 || std::wstring_view(cls) != L"AtriumDesktopAgentDropOverlay")
                return TRUE;
            if (q->expectedRect) {
                RECT rc{};
                if (!IsWindowVisible(hwnd) || !GetWindowRect(hwnd, &rc) || !EqualRect(&rc, q->expectedRect))
                    return TRUE;
            }
            const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            BYTE alpha = 0;
            DWORD flags = 0;
            if ((ex & (WS_EX_LAYERED | WS_EX_TRANSPARENT)) != (WS_EX_LAYERED | WS_EX_TRANSPARENT) ||
                !GetLayeredWindowAttributes(hwnd, nullptr, &alpha, &flags) || (flags & LWA_ALPHA) == 0 || alpha != 255) {
                q->clickThroughOk = false;
            }
            q->overlayHwnd = hwnd;
            ++q->count;
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&query));
    if (clickThroughOkOut)
        *clickThroughOkOut = query.clickThroughOk;
    if (overlayHwndOut)
        *overlayHwndOut = query.overlayHwnd;
    return query.count;
}

HANDLE SpawnE2EHelperProcess(const std::wstring& args, winrt::handle* trackOut, DWORD& errOut)
{
    errOut = 0;
    const std::wstring exe = ModulePath();
    if (exe.empty()) {
        errOut = ERROR_FILE_NOT_FOUND;
        return nullptr;
    }
    std::wstring cmdLine = L"\"" + exe + L"\" " + args + DataDirectoryArgs();
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), cmdLine.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        errOut = GetLastError();
        return nullptr;
    }
    CloseHandle(pi.hThread);
    if (trackOut) {
        HANDLE dup = nullptr;
        DuplicateHandle(GetCurrentProcess(), pi.hProcess, GetCurrentProcess(), &dup, 0, FALSE, DUPLICATE_SAME_ACCESS);
        trackOut->attach(dup);
    }
    return pi.hProcess;
}

HANDLE SpawnChildAgentProcess(DWORD corePid, uint64_t gen, const std::wstring& cmdPipe, const std::wstring& evtPipe, winrt::handle* trackOut, DWORD& errOut)
{
    return SpawnE2EHelperProcess(L"--child-agent " + std::to_wstring(corePid) + L" " + std::to_wstring(gen) + L" \"" + cmdPipe + L"\" \"" + evtPipe + L"\"",
                                 trackOut, errOut);
}

HANDLE SpawnMockCmdChildProcess(uint64_t gen, const std::wstring& cmdPipe, const std::wstring& evtPipe, const std::wstring& startedEvt,
                                const std::wstring& gateEvt, const std::wstring& rejEvt, winrt::handle* trackOut, DWORD& errOut)
{
    return SpawnE2EHelperProcess(L"--mock-cmd-child " + std::to_wstring(gen) + L" \"" + cmdPipe + L"\" \"" + evtPipe + L"\" \"" + startedEvt + L"\" \"" +
                                     gateEvt + L"\" \"" + rejEvt + L"\"",
                                 trackOut, errOut);
}

int RunMockCmdChild(int argc, LPWSTR* argv)
{
    if (argc < 8)
        return 1;
    const uint64_t gen = std::wcstoull(argv[2], nullptr, 10);
    const std::wstring cmdPipe = argv[3];
    const std::wstring evtPipe = argv[4];
    const auto openEvt = [](const wchar_t* n) {
        return std::wstring_view(n) == L"-" ? winrt::handle{} : winrt::handle{OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, n)};
    };
    const winrt::handle started{openEvt(argv[5])};
    const winrt::handle gate{openEvt(argv[6])};
    const winrt::handle rej{openEvt(argv[7])};
    const winrt::handle srv{CreateSameUserNamedPipeServer(cmdPipe)};
    const winrt::handle ev{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const winrt::handle stop{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    OVERLAPPED ov{};
    ov.hEvent = ev.get();
    if (srv.get() == INVALID_HANDLE_VALUE || !ev || !stop || !ConnectNamedPipeOverlapped(srv.get(), ov, stop.get()))
        return 1;
    const DWORD pid = GetCurrentProcessId();
    for (std::string raw; WaitForSingleObject(stop.get(), 0) == WAIT_TIMEOUT;) {
        bool disc = false;
        AgentCommandMessage cmd;
        if (!ReadPipeMessageOverlapped(srv.get(), ov, stop.get(), raw, disc) || !ValidateAndParseAgentCommand(raw, cmd))
            break;
        AgentCommandReply reply{true, pid, gen, HostSendStatus::Sent, false, L""};
        if (cmd.type == AgentCommandType::Ping && evtPipe != L"-") {
            std::string evtReply;
            AgentEventMessage snap{AgentEventType::TraySnapshot};
            if (!SendNamedPipeOneShot(evtPipe, SerializeAgentEvent(snap), evtReply, 600) && rej)
                SetEvent(rej.get());
            if (started)
                SetEvent(started.get());
            if (gate)
                WaitForSingleObject(gate.get(), 4000);
        } else if (cmd.type == AgentCommandType::SyncDropBars) {
            if (started)
                SetEvent(started.get());
            if (gate)
                WaitForSingleObject(gate.get(), 4000);
        }
        if (!WritePipeMessageOverlapped(srv.get(), ov, stop.get(), SerializeAgentCommandReply(reply)) || cmd.type == AgentCommandType::Quit)
            break;
    }
    DisconnectNamedPipe(srv.get());
    return 0;
}

bool MaybeRunChildProcess(int& exitCodeOut)
{
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv)
        return false;
    struct ArgvGuard {
        LPWSTR* ptr = nullptr;
        explicit ArgvGuard(LPWSTR* p) : ptr(p) {}
        ~ArgvGuard()
        {
            if (ptr)
                LocalFree(static_cast<HLOCAL>(ptr));
        }
        ArgvGuard(const ArgvGuard&) = delete;
        ArgvGuard& operator=(const ArgvGuard&) = delete;
    } argvGuard(argv);

    if (argc >= 8 && std::wstring_view(argv[1]) == L"--mock-cmd-child") {
        exitCodeOut = RunMockCmdChild(argc, argv);
        return true;
    }
    if (argc >= 6 && std::wstring_view(argv[1]) == L"--child-agent") {
        const DWORD corePid = static_cast<DWORD>(std::wcstoul(argv[2], nullptr, 10));
        const uint64_t gen = std::wcstoull(argv[3], nullptr, 10);
        DesktopAgentHostOptions opts;
        opts.cmdPipeOverride = argv[4];
        opts.evtPipeOverride = argv[5];
        exitCodeOut = RunDesktopAgentWithOptions(corePid, gen, GetModuleHandleW(nullptr), opts);
        return true;
    }
    return false;
}

TEST(DesktopAgentE2eTest, RealMultiProcessAgentLifecycle)
{
    constexpr uint64_t kGen = 9000000000000000101ULL;
    const DWORD selfPid = GetCurrentProcessId();
    const std::wstring cmdPipe = UniquePipe(L"ProcCmd", 1);
    const std::wstring evtPipe = UniquePipe(L"ProcEvt", 1);
    ChildProcsGuard childProcs;

    DesktopAgentClientOptions opts;
    opts.corePid = selfPid;
    opts.generation = kGen;
    opts.cmdPipeOverride = cmdPipe;
    opts.evtPipeOverride = evtPipe;
    opts.launchSupervisor = true;
    opts.allowSameProcessPeer = false;
    opts.allowElevatedTestPeer = true;
    opts.pingWaitMs = 4000;
    opts.spawnAgentOverride = [&](const std::wstring&, DWORD& errOut) -> HANDLE {
        winrt::handle tracked;
        HANDLE proc = SpawnChildAgentProcess(selfPid, kGen, cmdPipe, evtPipe, &tracked, errOut);
        if (proc)
            childProcs.Add(std::move(tracked));
        return proc;
    };

    const RECT barRect{20, 20, 140, 60};
    {
        DesktopAgentClient client({}, opts);
        ASSERT_TRUE(WaitUntil([&] { return client.Running() && client.EvtServerReady(); }, 5000)) << "real child agent #1 spawned and EvtServerReady";
        const DWORD pid1 = client.AgentPid();
        EXPECT_TRUE(pid1 != 0 && pid1 != selfPid) << "child agent #1 runs in separate OS process";
        client.SyncDropBars({{1, barRect, true}});
        bool clickThroughOk1 = false;
        HWND overlay1 = nullptr;
        EXPECT_TRUE(WaitUntil([&] { return CountOverlayWindowsForPid(pid1, &barRect, &clickThroughOk1, &overlay1) == 1; }, 3000) && clickThroughOk1)
            << "SyncDropBars created layered click-through overlay in child #1";
        const POINT barMid{(barRect.left + barRect.right) / 2, (barRect.top + barRect.bottom) / 2};
        EXPECT_TRUE(overlay1 != nullptr && WindowFromPoint(barMid) != overlay1) << "layered+transparent drop overlay passes WindowFromPoint click-through";

        HANDLE proc1 = nullptr;
        {
            std::lock_guard lock(childProcs.mu);
            if (!childProcs.procs.empty())
                proc1 = childProcs.procs.front().get();
        }
        ASSERT_TRUE(proc1 != nullptr && TerminateProcess(proc1, 1) != FALSE) << "terminated child agent #1";
        ASSERT_TRUE(WaitUntil([&] { return client.Running() && client.AgentPid() != 0 && client.AgentPid() != pid1; }, 8000))
            << "supervisor detected exit and respawned child agent #2";
        const DWORD pid2 = client.AgentPid();
        EXPECT_TRUE(pid2 != 0 && pid2 != selfPid && pid2 != pid1) << "child agent #2 has new OS PID";
        bool clickThroughOk2 = false;
        EXPECT_TRUE(WaitUntil([&] { return CountOverlayWindowsForPid(pid2, &barRect, &clickThroughOk2) == 1; }, 4000) && clickThroughOk2)
            << "supervisor automatically replayed click-through SyncDropBars to child #2";
        client.Shutdown();
    }
    childProcs.Cleanup();
}

TEST(DesktopAgentE2eTest, WaitOverlappedTimeoutWithCompletedWrite)
{
    const std::wstring pipeName = UniquePipe(L"TimeoutWrite", 10);
    const winrt::handle srv{CreateSameUserNamedPipeServer(pipeName)};
    const winrt::handle ev{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const winrt::handle quit{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const winrt::handle readDone{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    ASSERT_TRUE(srv.get() != INVALID_HANDLE_VALUE && ev && quit && readDone) << "created pipe for SendPipeRequestOverlapped timeout test";
    std::string serverGot;
    {
        StopThreadGuard srvGuard;
        srvGuard.stopEvent = quit.get();
        srvGuard.th = std::thread([&] {
            OVERLAPPED ov{};
            ov.hEvent = ev.get();
            if (!ConnectNamedPipeOverlapped(srv.get(), ov, quit.get()))
                return;
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            bool disc = false;
            ReadPipeMessageOverlapped(srv.get(), ov, quit.get(), serverGot, disc);
            SetEvent(readDone.get());
            WaitForSingleObject(quit.get(), 500);
            DisconnectNamedPipe(srv.get());
        });
        const winrt::handle cli{ConnectSameUserPipeClient(pipeName, 2000, quit.get())};
        EXPECT_TRUE(cli.get() != INVALID_HANDLE_VALUE && cli) << "connected to delayed-reply pipe server";
        if (cli.get() != INVALID_HANDLE_VALUE) {
            std::string replyOut;
            bool writeCompleted = false;
            const bool ok = SendPipeRequestOverlapped(cli.get(), R"({"cmd":"ping"})", replyOut, 120, nullptr, &writeCompleted);
            EXPECT_TRUE(!ok && writeCompleted && replyOut.empty()) << "SendPipeRequestOverlapped times out with writeCompleted=true when reply withheld";
            EXPECT_TRUE(WaitForSingleObject(readDone.get(), 1000) == WAIT_OBJECT_0 && serverGot == R"({"cmd":"ping"})")
                << "server actually received the completed write";
        }
    }

    // Unwritten failure paths -> writeCompleted=false, HostSendStatus::NotSent.
    std::string unusedReply;
    bool invalidWriteCompleted = true;
    EXPECT_TRUE(!SendPipeRequestOverlapped(INVALID_HANDLE_VALUE, R"({"cmd":"ping"})", unusedReply, 100, nullptr, &invalidWriteCompleted) &&
                !invalidWriteCompleted)
        << "invalid handle returns false with writeCompleted=false";

    const std::wstring discPipe = UniquePipe(L"DiscWrite", 11);
    const winrt::handle discSrv{CreateSameUserNamedPipeServer(discPipe)};
    const winrt::handle discEv{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const winrt::handle discQuit{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const winrt::handle srvClosed{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    ASSERT_TRUE(discSrv.get() != INVALID_HANDLE_VALUE && discEv && discQuit && srvClosed) << "created disconnect pipe handles";
    {
        StopThreadGuard discGuard;
        discGuard.stopEvent = discQuit.get();
        discGuard.th = std::thread([&] {
            OVERLAPPED ov{};
            ov.hEvent = discEv.get();
            if (ConnectNamedPipeOverlapped(discSrv.get(), ov, discQuit.get()))
                DisconnectNamedPipe(discSrv.get());
            SetEvent(srvClosed.get());
        });
        const winrt::handle discCli{ConnectSameUserPipeClient(discPipe, 2000, discQuit.get())};
        if (discCli.get() != INVALID_HANDLE_VALUE && discCli && discGuard.th.joinable())
            discGuard.th.join();
        discGuard.StopAndJoin();
        if (discCli.get() != INVALID_HANDLE_VALUE) {
            WaitForSingleObject(srvClosed.get(), 1000);
            bool discWriteCompleted = true;
            EXPECT_TRUE(!SendPipeRequestOverlapped(discCli.get(), R"({"cmd":"ping"})", unusedReply, 100, nullptr, &discWriteCompleted) && !discWriteCompleted)
                << "disconnected pipe fails pre-write with writeCompleted=false";
        }
    }

    // DesktopAgentClient::Send returns Unknown (skipping Explorer fallback) when write succeeds and reply times out.
    const std::wstring cmdPipe = UniquePipe(L"SlowReplyCmd", 12);
    const std::wstring evtPipe = UniquePipe(L"SlowReplyEvt", 12);
    const DWORD selfPid = GetCurrentProcessId();
    const uint64_t gen = 222;
    const winrt::handle stopSlow{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const winrt::handle slowEv{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    ASSERT_TRUE(stopSlow && slowEv) << "created slow-reply events";
    std::atomic_int sendObserved{0};
    StopThreadGuard slowGuard;
    slowGuard.stopEvent = stopSlow.get();
    slowGuard.th = std::thread([&] {
        const winrt::handle pipe{CreateSameUserNamedPipeServer(cmdPipe)};
        OVERLAPPED ov{};
        ov.hEvent = slowEv.get();
        if (pipe.get() == INVALID_HANDLE_VALUE || !ConnectNamedPipeOverlapped(pipe.get(), ov, stopSlow.get()))
            return;
        while (WaitForSingleObject(stopSlow.get(), 0) == WAIT_TIMEOUT) {
            std::string raw;
            bool disc = false;
            AgentCommandMessage cmd;
            if (!ReadPipeMessageOverlapped(pipe.get(), ov, stopSlow.get(), raw, disc) || !ValidateAndParseAgentCommand(raw, cmd))
                break;
            if (cmd.type == AgentCommandType::Ping) {
                AgentCommandReply r{true, selfPid, gen};
                if (!WritePipeMessageOverlapped(pipe.get(), ov, stopSlow.get(), SerializeAgentCommandReply(r)))
                    break;
            } else if (cmd.type == AgentCommandType::TraySend) {
                sendObserved.fetch_add(1);
                WaitForSingleObject(stopSlow.get(), 2500);
                break;
            } else {
                AgentCommandReply r{true};
                if (!WritePipeMessageOverlapped(pipe.get(), ov, stopSlow.get(), SerializeAgentCommandReply(r)))
                    break;
            }
        }
        DisconnectNamedPipe(pipe.get());
    });
    DesktopAgentClientOptions clientOpts{0, selfPid, gen, cmdPipe, evtPipe, true, false, true, [](const std::wstring&, DWORD& e) -> HANDLE {
                                             e = 0;
                                             return nullptr;
                                         }};
    {
        DesktopAgentClient client({}, clientOpts);
        ASSERT_TRUE(WaitUntil([&] { return client.Running(); })) << "slow-reply mock server connected";
        TrayModel model(nullptr, 0);
        model.SetDesktopAgent(&client);
        TrayAgentResetGuard resetGuard(&model);
        TrayIcon icon;
        icon.hostKey = L"test:timeout";
        icon.tip = L"AtriumTestNoExplorerFallback";
        const DWORD beforeSynth = TrayModel::LastSyntheticInput();
        const ULONGLONG start = GetTickCount64();
        model.Click(icon, false, RECT{0, 0, 20, 20});
        EXPECT_LT(GetTickCount64() - start, 1000ULL) << "The UI must not wait for the 1500 ms pipe timeout";
        ASSERT_TRUE(WaitUntil([&] { return sendObserved.load() > 0; }));
        model.SetDesktopAgent(nullptr);
        EXPECT_TRUE(sendObserved.load() == 1 && TrayModel::LastSyntheticInput() == beforeSynth)
            << "TraySend reply timeout returns Unknown and skips Explorer fallback";
        SetEvent(stopSlow.get());
        client.Shutdown();
        EXPECT_EQ(client.Send(L"test:timeout", tray::HostAction::Left, POINT{1, 1}), HostSendStatus::NotSent) << "Send returns NotSent after agent shutdown";
    }
}

TEST(DesktopAgentE2eTest, OverlayShowFailure)
{
    const RECT barRect{30, 30, 150, 70};
    {
        const std::wstring cmdPipe = UniquePipe(L"ShowFailCmd", 20);
        const winrt::handle stopEvt{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        ASSERT_TRUE(stopEvt) << "create stopEvt";
        DesktopAgentHostOptions failOpts;
        failOpts.cmdPipeOverride = cmdPipe;
        failOpts.evtPipeOverride = UniquePipe(L"ShowFailEvt", 20);
        failOpts.stopEvent = stopEvt.get();
        failOpts.failOverlayShowForTest = true;
        std::atomic<int> hostExit{-1};
        StopThreadGuard hostGuard;
        hostGuard.stopEvent = stopEvt.get();
        hostGuard.th = std::thread([&] { hostExit.store(RunDesktopAgentWithOptions(GetCurrentProcessId(), 300, GetModuleHandleW(nullptr), failOpts)); });

        const winrt::handle pipe{ConnectSameUserPipeClient(cmdPipe, 3000)};
        EXPECT_TRUE(pipe.get() != INVALID_HANDLE_VALUE && pipe) << "connected to failOverlayShowForTest host";
        if (pipe.get() != INVALID_HANDLE_VALUE) {
            std::string rawReply;
            AgentCommandReply reply;
            AgentCommandMessage syncCmd{AgentCommandType::SyncDropBars, false, {}, L"", tray::HostAction::Left, {}, {}, {{1, barRect, true}}};
            EXPECT_TRUE(SendPipeRequestOverlapped(pipe.get(), SerializeAgentCommand(syncCmd), rawReply, 2000) &&
                        ValidateAndParseAgentCommandReply(rawReply, reply) && !reply.ok && reply.error == L"overlay_sync_failed")
                << "failOverlayShowForTest returns overlay_sync_failed";
            EXPECT_EQ(CountOverlayWindowsForPid(GetCurrentProcessId()), 0) << "failed overlay show leaves zero hidden overlay windows";
            AgentCommandMessage quitCmd{AgentCommandType::Quit};
            SendPipeRequestOverlapped(pipe.get(), SerializeAgentCommand(quitCmd), rawReply, 2000);
        }
        hostGuard.StopAndJoin();
        EXPECT_EQ(hostExit.load(), 0) << "failOverlayShowForTest host exited cleanly";
    }
    {
        const std::wstring cmdPipe = UniquePipe(L"ShowOkCmd", 21);
        const winrt::handle stopEvt{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        ASSERT_TRUE(stopEvt) << "create stopEvt";
        DesktopAgentHostOptions okOpts{cmdPipe, UniquePipe(L"ShowOkEvt", 21), 5000, stopEvt.get()};
        std::atomic<int> hostExit{-1};
        StopThreadGuard hostGuard;
        hostGuard.stopEvent = stopEvt.get();
        hostGuard.th = std::thread([&] { hostExit.store(RunDesktopAgentWithOptions(GetCurrentProcessId(), 301, GetModuleHandleW(nullptr), okOpts)); });

        const winrt::handle pipe{ConnectSameUserPipeClient(cmdPipe, 3000)};
        if (pipe.get() != INVALID_HANDLE_VALUE) {
            std::string rawReply;
            AgentCommandReply reply;
            AgentCommandMessage syncCmd{AgentCommandType::SyncDropBars, false, {}, L"", tray::HostAction::Left, {}, {}, {{1, barRect, true}}};
            EXPECT_TRUE(SendPipeRequestOverlapped(pipe.get(), SerializeAgentCommand(syncCmd), rawReply, 2000) &&
                        ValidateAndParseAgentCommandReply(rawReply, reply) && reply.ok)
                << "SyncDropBars succeeds cleanly when failOverlayShowForTest is false";
            EXPECT_EQ(CountOverlayWindowsForPid(GetCurrentProcessId(), &barRect), 1) << "healthy host shows visible overlay window";
            AgentCommandMessage quitCmd{AgentCommandType::Quit};
            SendPipeRequestOverlapped(pipe.get(), SerializeAgentCommand(quitCmd), rawReply, 2000);
        }
        hostGuard.StopAndJoin();
        EXPECT_EQ(hostExit.load(), 0) << "healthy overlay host exited cleanly";
    }
}

TEST(DesktopAgentE2eTest, ConcurrentReplayConvergence)
{
    // Concurrent ReplayDesiredState (Layout A delayed) + rapid UI SyncDropBars(Layout B) converges to Layout B.
    const std::vector<AgentBarRect> layoutA{{1, RECT{0, 0, 100, 40}, true}};
    const std::vector<AgentBarRect> layoutB{{2, RECT{0, 50, 200, 90}, true}};
    const std::wstring cmdPipe = UniquePipe(L"RaceCmd", 22);
    const std::wstring evtPipe = UniquePipe(L"RaceEvt", 22);
    const DWORD selfPid = GetCurrentProcessId();
    const uint64_t gen = 302;
    const winrt::handle srvStop{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const winrt::handle srvEv{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const winrt::handle syncAStarted{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const winrt::handle allowSyncAReply{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    ASSERT_TRUE(srvStop && srvEv && syncAStarted && allowSyncAReply) << "create convergence events";

    std::mutex layoutsMu;
    std::vector<std::vector<AgentBarRect>> receivedLayouts;

    StopThreadGuard mockSrvGuard;
    mockSrvGuard.stopEvent = srvStop.get();
    EventSetGuard allowReleaseGuard(allowSyncAReply.get());

    DesktopAgentClientOptions raceOpts{0,
                                       selfPid,
                                       gen,
                                       cmdPipe,
                                       evtPipe,
                                       true,
                                       false,
                                       true,
                                       [](const std::wstring&, DWORD& e) -> HANDLE {
                                           e = 0;
                                           return nullptr;
                                       },
                                       3000};
    DesktopAgentClient client({}, raceOpts);
    client.SyncDropBars(layoutA);

    mockSrvGuard.th = std::thread([&] {
        const winrt::handle srv{CreateSameUserNamedPipeServer(cmdPipe)};
        OVERLAPPED ov{};
        ov.hEvent = srvEv.get();
        if (srv.get() == INVALID_HANDLE_VALUE || !ConnectNamedPipeOverlapped(srv.get(), ov, srvStop.get()))
            return;
        while (WaitForSingleObject(srvStop.get(), 0) == WAIT_TIMEOUT) {
            std::string raw;
            bool disc = false;
            AgentCommandMessage cmd;
            if (!ReadPipeMessageOverlapped(srv.get(), ov, srvStop.get(), raw, disc) || !ValidateAndParseAgentCommand(raw, cmd))
                break;
            AgentCommandReply reply;
            if (cmd.type == AgentCommandType::Ping) {
                reply.ok = true;
                reply.pid = selfPid;
                reply.generation = gen;
            } else if (cmd.type == AgentCommandType::Quit) {
                reply.ok = true;
            } else if (cmd.type == AgentCommandType::SyncDropBars) {
                if (cmd.bars == layoutA) {
                    SetEvent(syncAStarted.get());
                    WaitForSingleObject(allowSyncAReply.get(), 2000);
                }
                {
                    std::lock_guard lock(layoutsMu);
                    receivedLayouts.push_back(cmd.bars);
                }
                reply.ok = true;
            }
            if (!WritePipeMessageOverlapped(srv.get(), ov, srvStop.get(), SerializeAgentCommandReply(reply)) || cmd.type == AgentCommandType::Quit)
                break;
        }
        DisconnectNamedPipe(srv.get());
    });

    ASSERT_EQ(WaitForSingleObject(syncAStarted.get(), 4000), WAIT_OBJECT_0) << "ReplayDesiredState started in-flight Layout A SyncDropBars";
    {
        std::jthread uiThread([&] { client.SyncDropBars(layoutB); });
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        SetEvent(allowSyncAReply.get());
    }

    EXPECT_TRUE(WaitUntil(
        [&] {
            std::lock_guard lock(layoutsMu);
            return receivedLayouts.size() >= 2;
        },
        3000))
        << "concurrent ReplayDesiredState + UI SyncDropBars flushed both updates";
    {
        std::lock_guard lock(layoutsMu);
        EXPECT_TRUE(receivedLayouts.size() == 2 && receivedLayouts[0] == layoutA && receivedLayouts[1] == layoutB)
            << "server converged to Layout B without Layout A overwriting it";
    }
    client.SyncDropBars(layoutB);
    {
        std::lock_guard lock(layoutsMu);
        EXPECT_EQ(receivedLayouts.size(), 2U) << "client confirmed Layout B and skipped redundant resend";
    }

    SetEvent(srvStop.get());
    client.Shutdown();
}

TEST(DesktopAgentE2eTest, EvtBlockedBeforeHandshakeAndTerminatedOnExit)
{
    const std::wstring cmdPipe = UniquePipe(L"EvtGateCmd", 30);
    const std::wstring evtPipe = UniquePipe(L"EvtGateEvt", 30);
    const std::wstring startedName = L"Local\\Atrium.E2E.PingStarted." + std::to_wstring(GetCurrentProcessId());
    const std::wstring gateName = L"Local\\Atrium.E2E.PingGate." + std::to_wstring(GetCurrentProcessId());
    const std::wstring rejName = L"Local\\Atrium.E2E.PrePingRej." + std::to_wstring(GetCurrentProcessId());
    const winrt::handle startedEvt{CreateEventW(nullptr, TRUE, FALSE, startedName.c_str())};
    const winrt::handle gateEvt{CreateEventW(nullptr, TRUE, FALSE, gateName.c_str())};
    const winrt::handle rejEvt{CreateEventW(nullptr, TRUE, FALSE, rejName.c_str())};
    ASSERT_TRUE(startedEvt && gateEvt && rejEvt) << "create evt gate events";
    EventSetGuard gateRelease(gateEvt.get());

    const DWORD selfPid = GetCurrentProcessId();
    const uint64_t gen = 400;
    std::atomic_int trayCalls{0};
    std::atomic_int spawnNum{0};
    ChildProcsGuard childProcs;

    DesktopAgentCallbacks cb;
    cb.onTrayChanged = [&] { trayCalls.fetch_add(1); };
    DesktopAgentClientOptions opts{0,
                                   selfPid,
                                   gen,
                                   cmdPipe,
                                   evtPipe,
                                   true,
                                   false,
                                   false,
                                   [&](const std::wstring&, DWORD& e) -> HANDLE {
                                       winrt::handle tracked;
                                       // Child #1 answers Ping as another instance (generation): rejected.
                                       HANDLE h = (spawnNum.fetch_add(1) == 0) ?
                                                      SpawnMockCmdChildProcess(gen + 1, cmdPipe, evtPipe, startedName, gateName, rejName, &tracked, e) :
                                                      SpawnChildAgentProcess(selfPid, gen, cmdPipe, evtPipe, &tracked, e);
                                       if (tracked)
                                           childProcs.Add(std::move(tracked));
                                       return h;
                                   },
                                   3000};
    opts.allowElevatedTestPeer = true;
    {
        DesktopAgentClient client(cb, opts);
        ASSERT_EQ(WaitForSingleObject(startedEvt.get(), 4000), WAIT_OBJECT_0) << "mock child paused inside first Ping handshake";
        EXPECT_TRUE(WaitForSingleObject(rejEvt.get(), 1000) == WAIT_OBJECT_0 && trayCalls.load() == 0)
            << "Evt rejected even genuine child PID before Ping handshake completed";
        SetEvent(gateEvt.get());
        ASSERT_TRUE(WaitUntil([&] { return client.Running() && client.AgentPid() != 0; }, 5000))
            << "verified child #2 connected after child #1 of another generation rejected";
        const DWORD pid2 = client.AgentPid();
        client.SetTrayHosting(true);
        EXPECT_TRUE(WaitUntil([&] { return trayCalls.load() >= 1; }, 4000)) << "child #2 Evt dispatched snapshot after verified handshake";

        HANDLE proc2 = nullptr;
        {
            std::lock_guard lock(childProcs.mu);
            if (childProcs.procs.size() >= 2)
                proc2 = childProcs.procs[1].get();
        }
        const int beforeExit = trayCalls.load();
        ASSERT_TRUE(proc2 != nullptr && TerminateProcess(proc2, 1) != FALSE) << "terminated child #2 to trigger ClearAgentStateOnExit";
        EXPECT_TRUE(WaitUntil([&] { return client.Running() && client.AgentPid() != 0 && client.AgentPid() != pid2 && trayCalls.load() > beforeExit; }, 8000))
            << "child #2 Evt torn down cleanly and child #3 Evt dispatched new snapshot after respawn";
        client.Shutdown();
    }
    childProcs.Cleanup();
}

TEST(DesktopAgentE2eTest, StaleConfirmDoesNotSkipRestartReplay)
{
    const std::wstring cmdPipe = UniquePipe(L"EpochCmd", 31);
    const std::wstring evtPipe = UniquePipe(L"EpochEvt", 31);
    const std::wstring syncStartedName = L"Local\\Atrium.E2E.Sync1Started." + std::to_wstring(GetCurrentProcessId());
    const std::wstring syncGateName = L"Local\\Atrium.E2E.Sync1Gate." + std::to_wstring(GetCurrentProcessId());
    const winrt::handle syncStarted{CreateEventW(nullptr, TRUE, FALSE, syncStartedName.c_str())};
    const winrt::handle syncGate{CreateEventW(nullptr, TRUE, FALSE, syncGateName.c_str())};
    ASSERT_TRUE(syncStarted && syncGate) << "create sync gate events";
    EventSetGuard gateRelease(syncGate.get());

    const DWORD selfPid = GetCurrentProcessId();
    const uint64_t gen = 401;
    const RECT barRect{10, 10, 110, 50};
    std::atomic_int spawnNum{0};
    ChildProcsGuard childProcs;

    DesktopAgentClientOptions opts{0,
                                   selfPid,
                                   gen,
                                   cmdPipe,
                                   evtPipe,
                                   true,
                                   false,
                                   false,
                                   [&](const std::wstring&, DWORD& e) -> HANDLE {
                                       winrt::handle tracked;
                                       HANDLE h = (spawnNum.fetch_add(1) == 0) ?
                                                      SpawnMockCmdChildProcess(gen, cmdPipe, L"-", syncStartedName, syncGateName, L"-", &tracked, e) :
                                                      SpawnChildAgentProcess(selfPid, gen, cmdPipe, evtPipe, &tracked, e);
                                       if (tracked)
                                           childProcs.Add(std::move(tracked));
                                       return h;
                                   },
                                   4000};
    opts.allowElevatedTestPeer = true;
    {
        DesktopAgentClient client({}, opts);
        ASSERT_TRUE(WaitUntil([&] { return client.Running() && client.AgentPid() != 0; }, 5000)) << "epoch test child #1 connected";
        const DWORD pid1 = client.AgentPid();
        {
            std::jthread syncThread([&] { client.SyncDropBars({{7, barRect, true}}); });
            ASSERT_EQ(WaitForSingleObject(syncStarted.get(), 4000), WAIT_OBJECT_0) << "child #1 SyncDropBars paused in-flight";
            SetEvent(syncGate.get());
            HANDLE proc1 = nullptr;
            {
                std::lock_guard lock(childProcs.mu);
                if (!childProcs.procs.empty())
                    proc1 = childProcs.procs[0].get();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            ASSERT_TRUE(proc1 != nullptr && TerminateProcess(proc1, 1) != FALSE) << "terminated child #1 concurrently with SyncDropBars reply";
        }
        ASSERT_TRUE(WaitUntil([&] { return client.Running() && client.AgentPid() != 0 && client.AgentPid() != pid1; }, 8000))
            << "supervisor respawned child #2 after concurrent exit";
        EXPECT_TRUE(WaitUntil([&] { return CountOverlayWindowsForPid(client.AgentPid(), &barRect) == 1; }, 4000))
            << "child #2 replayed SyncDropBars despite concurrent child #1 reply";
        client.Shutdown();
    }
    childProcs.Cleanup();
}

TEST(DesktopAgentE2eTest, SnapshotPostFailureRetriesUntilAck)
{
    const std::wstring evtPipe = UniquePipe(L"PostFailEvt", 32);
    const winrt::handle stop{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const winrt::handle ev{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const winrt::handle hostReady{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const winrt::handle delivered{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    ASSERT_TRUE(stop && ev && hostReady && delivered) << "create post-fail events";
    std::atomic_int dropCount{0};
    StopThreadGuard mockEvtGuard;
    mockEvtGuard.stopEvent = stop.get();
    mockEvtGuard.th = std::thread([&] {
        OVERLAPPED ov{};
        ov.hEvent = ev.get();
        for (int i = 0; i < 2; ++i) {
            const winrt::handle deadSrv{CreateSameUserNamedPipeServer(evtPipe)};
            std::string raw;
            bool disc = false;
            if (deadSrv.get() == INVALID_HANDLE_VALUE || !ConnectNamedPipeOverlapped(deadSrv.get(), ov, stop.get()))
                return;
            if (ReadPipeMessageOverlapped(deadSrv.get(), ov, stop.get(), raw, disc))
                dropCount.fetch_add(1);
            DisconnectNamedPipe(deadSrv.get());
        }
        const winrt::handle srv{CreateSameUserNamedPipeServer(evtPipe)};
        if (srv.get() == INVALID_HANDLE_VALUE || !ConnectNamedPipeOverlapped(srv.get(), ov, stop.get()))
            return;
        std::string raw;
        bool disc = false;
        AgentEventMessage evt;
        if (ReadPipeMessageOverlapped(srv.get(), ov, stop.get(), raw, disc) && ValidateAndParseAgentEvent(raw, evt) &&
            evt.type == AgentEventType::TraySnapshot &&
            WritePipeMessageOverlapped(srv.get(), ov, stop.get(), SerializeAgentEventReply(AgentEventReply{true}))) {
            SetEvent(delivered.get());
        }
        DisconnectNamedPipe(srv.get());
    });

    std::function<void()> pushSnap;
    DesktopAgentHostOptions opts{UniquePipe(L"PostFailCmd", 32),
                                 evtPipe,
                                 5000,
                                 stop.get(),
                                 {},
                                 false,
                                 [&](auto s, const auto&) {
                                     pushSnap = std::move(s);
                                     SetEvent(hostReady.get());
                                 },
                                 false,
                                 2};
    std::atomic<int> exitCode{-1};
    StopThreadGuard hostGuard;
    hostGuard.stopEvent = stop.get();
    hostGuard.th = std::thread([&] { exitCode.store(RunDesktopAgentWithOptions(GetCurrentProcessId(), 402, GetModuleHandleW(nullptr), opts)); });
    ASSERT_EQ(WaitForSingleObject(hostReady.get(), 3000), WAIT_OBJECT_0) << "post-fail test host ready";
    if (pushSnap)
        pushSnap();
    EXPECT_TRUE(WaitForSingleObject(delivered.get(), 5000) == WAIT_OBJECT_0 && dropCount.load() == 2)
        << "resyncNeeded_ persisted past PostMessage failure and delivered TraySnapshot on retry";
    mockEvtGuard.StopAndJoin();
    hostGuard.StopAndJoin();
    EXPECT_EQ(exitCode.load(), 0) << "post-fail test host exited cleanly";
}

} // namespace

int main(int argc, char** argv)
{
    int childExit = 0;
    if (MaybeRunChildProcess(childExit))
        return childExit;

    struct MtaGuard {
        MtaGuard() { winrt::init_apartment(winrt::apartment_type::multi_threaded); }
        ~MtaGuard() { winrt::uninit_apartment(); }
        MtaGuard(const MtaGuard&) = delete;
        MtaGuard& operator=(const MtaGuard&) = delete;
    } mta;

    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
