#include "shell/desktop_agent_client.h"
#include "shell/desktop_agent_host.h"
#include "shell/desktop_agent_ipc.h"
#include "shell/tray_model.h"
#include "win32_path.h"

#include <gtest/gtest.h>
#include <windows.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/base.h>

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

using namespace atrium;

namespace {

std::wstring UniquePipe(const wchar_t* tag, uint64_t suffix)
{
    return L"\\\\.\\pipe\\Atrium.DesktopAgent.Test." + std::wstring(tag) + L"." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(suffix);
}

template<class Pred> bool WaitUntil(Pred&& pred, DWORD timeoutMs = 3000)
{
    for (const ULONGLONG deadline = GetTickCount64() + timeoutMs; GetTickCount64() < deadline;) {
        if (pred())
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

DesktopAgentClientOptions MakeLoopbackOpts(const std::wstring& cmdPipe, const std::wstring& evtPipe, DWORD pid, uint64_t gen, DWORD pingWaitMs = 2000,
                                           bool unboundEvt = false)
{
    DesktopAgentClientOptions opts;
    opts.corePid = pid;
    opts.generation = gen;
    opts.cmdPipeOverride = cmdPipe;
    opts.evtPipeOverride = evtPipe;
    opts.allowSameProcessPeer = true;
    opts.allowUnboundTestEvtPeer = unboundEvt;
    opts.pingWaitMs = pingWaitMs;
    opts.spawnAgentOverride = [](const std::wstring&, DWORD& errOut) -> HANDLE {
        errOut = 0;
        return nullptr;
    };
    return opts;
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

struct ChildProcessGuard {
    HANDLE process = nullptr;
    ~ChildProcessGuard() { TerminateAndClose(); }
    void TerminateAndClose()
    {
        if (process) {
            TerminateProcess(process, 0);
            WaitForSingleObject(process, 2000);
            CloseHandle(process);
            process = nullptr;
        }
    }
    ChildProcessGuard() = default;
    ChildProcessGuard(const ChildProcessGuard&) = delete;
    ChildProcessGuard& operator=(const ChildProcessGuard&) = delete;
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

struct WindowClassGuard {
    const wchar_t* className = nullptr;
    HINSTANCE instance = nullptr;
    bool registered = false;
    ~WindowClassGuard()
    {
        if (registered && className)
            UnregisterClassW(className, instance);
    }
    WindowClassGuard() = default;
    WindowClassGuard(const WindowClassGuard&) = delete;
    WindowClassGuard& operator=(const WindowClassGuard&) = delete;
};

struct MessageWindowGuard {
    HWND hwnd = nullptr;
    ~MessageWindowGuard()
    {
        if (hwnd)
            DestroyWindow(hwnd);
    }
    MessageWindowGuard() = default;
    MessageWindowGuard(const MessageWindowGuard&) = delete;
    MessageWindowGuard& operator=(const MessageWindowGuard&) = delete;
};

struct MockCmdServer {
    winrt::handle stop{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    winrt::handle ev{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    std::thread th;

    template<class Fn> MockCmdServer(const std::wstring& pipeName, DWORD selfPid, uint64_t gen, Fn handler, bool acceptLoop = false)
    {
        th = std::thread([this, pipeName, selfPid, gen, h = std::move(handler), acceptLoop] {
            do {
                const winrt::handle srv{CreateSameUserNamedPipeServer(pipeName)};
                OVERLAPPED ov{};
                ov.hEvent = ev.get();
                if (srv.get() == INVALID_HANDLE_VALUE || !ConnectNamedPipeOverlapped(srv.get(), ov, stop.get()))
                    break;
                while (WaitForSingleObject(stop.get(), 0) == WAIT_TIMEOUT) {
                    std::string raw;
                    bool disc = false;
                    AgentCommandMessage cmd;
                    if (!ReadPipeMessageOverlapped(srv.get(), ov, stop.get(), raw, disc) || !ValidateAndParseAgentCommand(raw, cmd))
                        break;
                    AgentCommandReply reply;
                    if (cmd.type == AgentCommandType::Ping) {
                        reply.ok = true;
                        reply.pid = selfPid;
                        reply.generation = gen;
                    } else if (cmd.type == AgentCommandType::Quit) {
                        reply.ok = true;
                    } else if (!h(cmd, reply)) {
                        break;
                    }
                    if (!WritePipeMessageOverlapped(srv.get(), ov, stop.get(), SerializeAgentCommandReply(reply)) || cmd.type == AgentCommandType::Quit)
                        break;
                }
                DisconnectNamedPipe(srv.get());
            } while (acceptLoop && WaitForSingleObject(stop.get(), 0) == WAIT_TIMEOUT);
        });
    }
    MockCmdServer(const MockCmdServer&) = delete;
    MockCmdServer& operator=(const MockCmdServer&) = delete;
    ~MockCmdServer() { Stop(); }
    void Stop()
    {
        if (stop)
            SetEvent(stop.get());
        if (th.joinable())
            th.join();
    }
};

void WriteNoReadOverlapped(HANDLE pipe, const std::string& payload)
{
    DWORD written = 0;
    OVERLAPPED ov{};
    const winrt::handle ev{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    ov.hEvent = ev.get();
    WriteFile(pipe, payload.data(), static_cast<DWORD>(payload.size()), &written, &ov);
    WaitForSingleObject(ev.get(), 1000);
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
}

TEST(DesktopAgentTest, PipeNames)
{
    const std::wstring cmd = DesktopAgentCommandPipeName(1, 4242, 7);
    const std::wstring evt = DesktopAgentEventPipeName(1, 4242, 7);
    EXPECT_EQ(cmd, L"\\\\.\\pipe\\Atrium.DesktopAgent.Cmd.1.4242.7") << "command pipe name format";
    EXPECT_EQ(evt, L"\\\\.\\pipe\\Atrium.DesktopAgent.Evt.1.4242.7") << "event pipe name format";
}

TEST(DesktopAgentTest, CommandSerialization)
{
    AgentCommandMessage cmd{AgentCommandType::TraySend, false, {}, L"guid:{1234}", tray::HostAction::Double, POINT{120, 400}, RECT{100, 380, 140, 420}};
    AgentCommandMessage parsed;
    EXPECT_TRUE(ValidateAndParseAgentCommand(SerializeAgentCommand(cmd), parsed)) << "parse valid tray-send";
    EXPECT_TRUE(parsed.type == AgentCommandType::TraySend && parsed.key == cmd.key && parsed.action == cmd.action && parsed.at.x == 120 && parsed.at.y == 400 &&
                EqualRect(&parsed.cell, &cmd.cell))
        << "tray-send fields + geometry match";

    AgentCommandMessage sync{AgentCommandType::SyncDropBars, false, {}, L"",
                             tray::HostAction::Left,         {},    {}, {{1, {0, 1000, 1920, 1080}, true}, {2, {1920, 1000, 3840, 1080}, false}}};
    AgentCommandMessage syncParsed;
    EXPECT_TRUE(ValidateAndParseAgentCommand(SerializeAgentCommand(sync), syncParsed) && syncParsed.bars == sync.bars) << "sync-drop-bars round-trip matches";

    AgentCommandReply reply{true, 777, (1ULL << 60) + 9, HostSendStatus::Partial, true};
    AgentCommandReply replyParsed;
    EXPECT_TRUE(ValidateAndParseAgentCommandReply(SerializeAgentCommandReply(reply), replyParsed) && replyParsed.ok && replyParsed.pid == 777 &&
                replyParsed.generation == reply.generation && replyParsed.sendStatus == HostSendStatus::Partial && replyParsed.higherIntegrity)
        << "command reply fields round-trip";
    reply.sendStatus = HostSendStatus::Unknown;
    EXPECT_TRUE(ValidateAndParseAgentCommandReply(SerializeAgentCommandReply(reply), replyParsed) && replyParsed.sendStatus == HostSendStatus::Unknown)
        << "command reply HostSendStatus::Unknown round-trips";
}

TEST(DesktopAgentTest, EventSerializationAndBounds)
{
    AgentEventMessage snap;
    snap.type = AgentEventType::TraySnapshot;
    AgentTrayIconDto icon{L"hwnd:100:1",
                          0x123456789ABCDEFULL,
                          1,
                          WM_APP + 5,
                          4,
                          true,
                          L"App Tip",
                          L"c:\\app\\test.exe",
                          555,
                          99,
                          false,
                          12,
                          true,
                          2,
                          2,
                          std::vector<uint8_t>(16, 0xAB)};
    snap.snapshot.icons.push_back(icon);
    AgentEventMessage snapParsed;
    EXPECT_TRUE(ValidateAndParseAgentEvent(SerializeAgentEvent(snap), snapParsed)) << "parse valid tray-snapshot";
    EXPECT_TRUE(snapParsed.snapshot.icons.size() == 1 && snapParsed.snapshot.icons[0].hwnd == icon.hwnd && snapParsed.snapshot.icons[0].pixels == icon.pixels &&
                snapParsed.snapshot.icons[0].flashing)
        << "tray-snapshot lossless hwnd + pixels + flashing";

    AgentEventMessage dragOver{AgentEventType::DragOver, {}, false, TrayHostYieldReason::None, POINT{50, 900}};
    AgentEventMessage dragParsed;
    EXPECT_TRUE(ValidateAndParseAgentEvent(SerializeAgentEvent(dragOver), dragParsed) && dragParsed.pt.x == 50 && dragParsed.pt.y == 900)
        << "drag-over round-trip";

    AgentEventMessage drop{AgentEventType::Drop, {}, false, TrayHostYieldReason::None, {}, L"app-1", {L"C:\\test\\a.txt", L"C:\\test\\b.txt"}};
    AgentEventMessage dropParsed;
    EXPECT_TRUE(ValidateAndParseAgentEvent(SerializeAgentEvent(drop), dropParsed) && dropParsed.key == drop.key && dropParsed.paths == drop.paths)
        << "drop round-trip";

    AgentCommandMessage cmdParsed;
    EXPECT_FALSE(ValidateAndParseAgentEvent(std::string(kMaxAgentMessageBytes + 1, 'a'), snapParsed)) << "reject event > 2MB";
    EXPECT_FALSE(ValidateAndParseAgentCommand(std::string(kMaxAgentMessageBytes + 1, 'a'), cmdParsed)) << "reject cmd > 2MB";
    AgentEventMessage badDrop = drop;
    badDrop.key.clear();
    EXPECT_FALSE(ValidateAndParseAgentEvent(SerializeAgentEvent(badDrop), dropParsed)) << "reject empty key drop";
    badDrop = drop;
    badDrop.paths.assign(kMaxAgentDropPaths + 1, L"C:\\x.txt");
    EXPECT_FALSE(IsValidAgentDropPayload(badDrop.key, badDrop.paths)) << "reject drop > 64";
    std::string overDropJson = R"({"evt":"drop","key":"k","paths":[)";
    for (size_t i = 0; i <= kMaxAgentDropPaths; ++i)
        overDropJson += (i > 0 ? R"(,"C:\\x")" : R"("C:\\x")");
    EXPECT_FALSE(ValidateAndParseAgentEvent(overDropJson + "]}", dropParsed)) << "reject drop json > 64 paths";
    const std::string longPathJson = R"({"evt":"drop","key":"k","paths":[")" + std::string(kMaxAgentPathLength + 1, 'a') + R"("]})";
    EXPECT_FALSE(ValidateAndParseAgentEvent(longPathJson, dropParsed)) << "reject drop json path > 4096";

    AgentTrayIconDto badIcon = icon;
    badIcon.width = kMaxAgentIconDimension + 1;
    badIcon.height = 1;
    badIcon.pixels.assign(static_cast<size_t>(badIcon.width) * 4, 0);
    EXPECT_FALSE(IsValidAgentTrayIconDto(badIcon)) << "reject icon > 256px";
    const std::string badIconJson = R"({"evt":"tray-snapshot","yielded":false,"yieldReason":"none","icons":[{"key":"k","hwnd":"1","uid":1,)"
                                    R"("callback":1,"version":4,"showTip":false,"tip":"","exe":"","pid":1,"imageVersion":"1","hidden":false,)"
                                    R"("added":"1","flashing":false,"width":257,"height":1,"pixels":"AAAA"}]})";
    EXPECT_FALSE(ValidateAndParseAgentEvent(badIconJson, snapParsed)) << "reject snapshot json > 256px";
    std::string tooManyIcons = R"({"evt":"tray-snapshot","yielded":false,"yieldReason":"none","icons":[)";
    for (size_t i = 0; i <= kMaxAgentTrayIcons; ++i)
        tooManyIcons += std::string(i > 0 ? "," : "") + R"({"key":"k","hwnd":"1","uid":1,"callback":1,"version":4,"showTip":false,)"
                                                        R"("tip":"","exe":"","pid":1,"imageVersion":"0","hidden":false,"added":"1","flashing":false})";
    EXPECT_FALSE(ValidateAndParseAgentEvent(tooManyIcons + "]}", snapParsed)) << "reject snapshot > 128 icons";
}

TEST(DesktopAgentTest, SupervisorPolicy)
{
    DesktopAgentSupervisorPolicy policy;
    EXPECT_TRUE(policy.RecordFailure(1000) && policy.NextDelayMs() == 500) << "failure 1 schedules 500ms restart";
    EXPECT_TRUE(!policy.ShouldRestart(1499) && policy.ShouldRestart(1500)) << "should restart at 500ms";
    policy.MarkRestartDispatched();
    EXPECT_FALSE(policy.ShouldRestart(2000)) << "dispatched restart clears pending flag";
    EXPECT_TRUE(policy.RecordFailure(2000) && policy.NextDelayMs() == 1500) << "failure 2 backoff is 1500ms";
    EXPECT_TRUE(policy.RecordFailure(4000) && policy.NextDelayMs() == 4000) << "failure 3 backoff is 4000ms";
    EXPECT_TRUE(!policy.RecordFailure(9000) && policy.exhausted && !policy.ShouldRestart(100000)) << "failure 4 exhausts attempts (degraded mode)";
    policy.RecordHealthy(100000);
    EXPECT_TRUE(policy.exhausted) << "not yet reset before healthy window";
    policy.RecordHealthy(100000 + DesktopAgentSupervisorPolicy::kHealthyResetMs);
    EXPECT_TRUE(!policy.exhausted && policy.failures == 0 && policy.RecordFailure(200000)) << "healthy period resets failure window";
}

TEST(DesktopAgentTest, LoopbackPipeAndClient)
{
    const std::wstring cmdPipe = UniquePipe(L"Cmd", 1);
    const std::wstring evtPipe = UniquePipe(L"Evt", 1);
    std::atomic_int trayCalls{0};
    std::atomic_int yieldCalls{0};
    std::atomic_int dropCalls{0};
    std::atomic_bool acceptDrop{true};
    std::wstring droppedKey;
    std::vector<std::wstring> droppedPaths;

    DesktopAgentCallbacks cb;
    cb.onTrayChanged = [&] { trayCalls.fetch_add(1); };
    cb.onYieldChanged = [&] { yieldCalls.fetch_add(1); };
    cb.onDragOver = [](POINT pt) { return AgentDragOverResult{pt.x >= 10 && pt.x <= 100, (pt.x >= 10 && pt.x <= 100) ? L"app-target" : L""}; };
    cb.onDropFiles = [&](const std::wstring& key, const std::vector<std::wstring>& paths) {
        if (!acceptDrop.load())
            return false;
        droppedKey = key;
        droppedPaths = paths;
        dropCalls.fetch_add(1);
        return true;
    };

    DesktopAgentClient client(cb, DesktopAgentClientOptions{0, 0, 1, cmdPipe, evtPipe, false, true});
    ASSERT_TRUE(WaitUntil([&] { return client.EvtServerReady(); })) << "DesktopAgentClient Evt pipe server ready";

    AgentEventMessage snap1;
    snap1.type = AgentEventType::TraySnapshot;
    snap1.snapshot.icons.push_back(
        AgentTrayIconDto{L"hwnd:1:1", 0, 0, 0, 0, false, L"", L"c:\\demo\\qq.exe", 888, 42, false, 0, true, 2, 2, std::vector<uint8_t>(16, 0x7F)});
    std::string replyRaw;
    AgentEventReply replyParsed;
    EXPECT_TRUE(SendNamedPipeOneShot(evtPipe, SerializeAgentEvent(snap1), replyRaw, 2000)) << "send snap1 over same-user pipe";
    EXPECT_TRUE(ValidateAndParseAgentEventReply(replyRaw, replyParsed) && replyParsed.ok) << "snap1 accepted";
    EXPECT_TRUE(client.Icons().size() == 1 && client.Icons()[0].image && client.Icons()[0].image->ByteSize() == 16) << "cached icon image present";
    EXPECT_TRUE(client.Flashing().size() == 1 && client.FlashingIcons().size() == 1) << "flashing state exposed";

    AgentEventMessage snap2 = snap1;
    snap2.snapshot.icons[0].width = 0;
    snap2.snapshot.icons[0].height = 0;
    snap2.snapshot.icons[0].pixels.clear();
    snap2.snapshot.yielded = true;
    snap2.snapshot.yieldReason = TrayHostYieldReason::OtherProcess;
    EXPECT_TRUE(SendNamedPipeOneShot(evtPipe, SerializeAgentEvent(snap2), replyRaw, 2000)) << "send snap2 with cached imageVersion";
    EXPECT_TRUE(client.Icons().size() == 1 && client.Icons()[0].image && client.Icons()[0].image->ByteSize() == 16) << "reused cached image by version";
    EXPECT_TRUE(client.Yielded() && client.YieldReason() == TrayHostYieldReason::OtherProcess) << "yield state updated";
    EXPECT_TRUE(trayCalls.load() >= 2 && yieldCalls.load() >= 1) << "tray and yield callbacks fired";

    auto sendEvt = [&](const AgentEventMessage& m) {
        return SendNamedPipeOneShot(evtPipe, SerializeAgentEvent(m), replyRaw, 2000) && ValidateAndParseAgentEventReply(replyRaw, replyParsed);
    };
    EXPECT_TRUE(sendEvt({AgentEventType::DragOver, {}, false, TrayHostYieldReason::None, POINT{50, 10}}) && replyParsed.allow &&
                replyParsed.key == L"app-target")
        << "drag-over allowed";
    AgentEventMessage drop{AgentEventType::Drop, {}, false, TrayHostYieldReason::None, {}, L"app-target", {L"C:\\file1.txt"}};
    acceptDrop.store(false);
    EXPECT_TRUE(sendEvt(drop) && replyParsed.ok && !replyParsed.allow && dropCalls.load() == 0) << "rejected drop returns allow=false";
    acceptDrop.store(true);
    EXPECT_TRUE(sendEvt(drop) && replyParsed.ok && replyParsed.allow && dropCalls.load() == 1 && droppedKey == L"app-target" && droppedPaths.size() == 1)
        << "drop callback accepted files";
    client.Shutdown();
}

TEST(DesktopAgentTest, EvtPeerBindingAndVerifyHelper)
{
    const std::wstring evtPipe = UniquePipe(L"UnboundEvt", 10);
    std::atomic_int trayCalls{0};
    DesktopAgentCallbacks cb;
    cb.onTrayChanged = [&] { trayCalls.fetch_add(1); };
    {
        DesktopAgentClient client(cb, DesktopAgentClientOptions{0, 0, 1, UniquePipe(L"UnboundCmd", 10), evtPipe, false, false});
        ASSERT_TRUE(WaitUntil([&] { return client.EvtServerReady(); })) << "unbound Evt test server ready";
        AgentEventMessage snap;
        snap.type = AgentEventType::TraySnapshot;
        std::string replyRaw;
        EXPECT_TRUE(!SendNamedPipeOneShot(evtPipe, SerializeAgentEvent(snap), replyRaw, 1000) && trayCalls.load() == 0)
            << "production Evt pipe rejects unbound peer before HandleEvent";
        client.Shutdown();
    }

    const std::wstring peerPipeName = UniquePipe(L"PeerVerify", 11);
    const winrt::handle srv{CreateSameUserNamedPipeServer(peerPipeName)};
    const winrt::handle evt{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const winrt::handle quit{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    ASSERT_TRUE(srv.get() != INVALID_HANDLE_VALUE && evt && quit) << "create loopback pipe for VerifyNamedPipePeerProcess";
    std::atomic_bool serverOk{false};
    std::atomic_bool wrongExeRejected{false};
    StopThreadGuard serverGuard;
    serverGuard.stopEvent = quit.get();
    serverGuard.th = std::thread([&] {
        OVERLAPPED ov{};
        ov.hEvent = evt.get();
        if (ConnectNamedPipeOverlapped(srv.get(), ov, quit.get())) {
            AgentPeerIdentity p1;
            AgentPeerIdentity p2;
            winrt::handle proc;
            serverOk.store(VerifyNamedPipePeerProcess(srv.get(), true, ModulePath(), false, p1, &proc) && p1.valid && p1.pid == GetCurrentProcessId() && proc);
            wrongExeRejected.store(!VerifyNamedPipePeerProcess(srv.get(), true, L"C:\\nonexistent\\other.exe", false, p2));
            DisconnectNamedPipe(srv.get());
        }
    });
    const winrt::handle cli{ConnectSameUserPipeClient(peerPipeName, 2000, quit.get())};
    EXPECT_TRUE(cli.get() != INVALID_HANDLE_VALUE && cli) << "connect client for VerifyNamedPipePeerProcess";
    if (cli.get() != INVALID_HANDLE_VALUE && cli) {
        AgentPeerIdentity srvPeer;
        EXPECT_TRUE(VerifyNamedPipePeerProcess(cli.get(), false, ModulePath(), false, srvPeer) && srvPeer.pid == GetCurrentProcessId())
            << "VerifyNamedPipePeerProcess verified server side";
        if (serverGuard.th.joinable())
            serverGuard.th.join();
    }
    serverGuard.StopAndJoin();
    EXPECT_TRUE(serverOk.load() && wrongExeRejected.load()) << "VerifyNamedPipePeerProcess checks exe path and PID";
}

TEST(DesktopAgentTest, SupervisorExhaustionAndHostRoundTrip)
{
    std::atomic_int spawnAttempts{0};
    auto failSpawn = [&](const std::wstring&, DWORD& errOut) -> HANDLE {
        spawnAttempts.fetch_add(1);
        errOut = ERROR_ACCESS_DENIED;
        return nullptr;
    };
    DesktopAgentClientOptions failOpts{0, 0, 1, UniquePipe(L"FailCmd", 2), UniquePipe(L"FailEvt", 2), true, false, false, failSpawn, 50};
    {
        DesktopAgentClient client({}, failOpts);
        EXPECT_TRUE(WaitUntil([&] { return client.Degraded(); }, 12000) && spawnAttempts.load() == DesktopAgentSupervisorPolicy::kMaxRestartAttempts + 1)
            << "supervisor exhausts 1 initial + 3 retries into degraded mode";
        client.Shutdown();
    }

    const std::wstring cmdPipe = UniquePipe(L"HostCmd", 3);
    const std::wstring evtPipe = UniquePipe(L"HostEvt", 3);
    const DWORD selfPid = GetCurrentProcessId();
    const uint64_t gen = 123456;
    std::atomic<int> hostExitCode{-1};
    std::jthread hostThread([&] { hostExitCode.store(RunDesktopAgent(selfPid, gen, GetModuleHandleW(nullptr), cmdPipe.c_str(), evtPipe.c_str())); });
    std::atomic<DWORD> notifiedPid{0};
    DesktopAgentCallbacks hostCb;
    hostCb.onAgentPidChanged = [&](DWORD pid) { notifiedPid.store(pid); };
    {
        DesktopAgentClient client(hostCb, MakeLoopbackOpts(cmdPipe, evtPipe, selfPid, gen, 3000));
        EXPECT_TRUE(WaitUntil([&] { return client.Running(); }, 5000) && client.AgentPid() == selfPid && notifiedPid.load() == selfPid)
            << "DesktopAgentClient connected to RunDesktopAgent";
        client.SyncDropBars({{1, RECT{10, 10, 110, 50}, true}});
        client.SyncDropBars({});
        client.Shutdown();
    }
    if (hostThread.joinable())
        hostThread.join();
    EXPECT_EQ(hostExitCode.load(), 0) << "RunDesktopAgent exited cleanly on quit";
}

TEST(DesktopAgentTest, SlowStaCommandTimeoutNoUaf)
{
    const std::wstring cmdPipe = UniquePipe(L"SlowCmd", 20);
    const winrt::handle stopEvt{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    ASSERT_TRUE(stopEvt) << "create stopEvt";
    std::atomic_int slowStarted{0};
    std::atomic_int slowFinished{0};
    std::atomic_int syncCalled{0};
    DesktopAgentHostOptions hostOpts{cmdPipe, UniquePipe(L"SlowEvt", 20), 50, stopEvt.get(), [&](const AgentCommandMessage& cmd) {
                                         if (cmd.type == AgentCommandType::SetTrayPlaces) {
                                             slowStarted.fetch_add(1);
                                             std::this_thread::sleep_for(std::chrono::milliseconds(180));
                                             slowFinished.fetch_add(1);
                                         } else if (cmd.type == AgentCommandType::SyncDropBars) {
                                             syncCalled.fetch_add(1);
                                         }
                                     }};
    std::atomic<int> exitCode{-1};
    StopThreadGuard hostGuard;
    hostGuard.stopEvent = stopEvt.get();
    hostGuard.th = std::thread([&] { exitCode.store(RunDesktopAgentWithOptions(GetCurrentProcessId(), 77, GetModuleHandleW(nullptr), hostOpts)); });

    const winrt::handle pipe{ConnectSameUserPipeClient(cmdPipe, 3000)};
    ASSERT_TRUE(pipe.get() != INVALID_HANDLE_VALUE && pipe) << "connected to slow-STA host";
    auto sendExpect = [&](HANDLE p, const AgentCommandMessage& c, bool ok, const wchar_t* err, const char* msg) {
        std::string raw;
        AgentCommandReply r;
        EXPECT_TRUE(SendPipeRequestOverlapped(p, SerializeAgentCommand(c), raw, 2000) && ValidateAndParseAgentCommandReply(raw, r) && r.ok == ok &&
                    (!err || r.error == err))
            << msg;
    };
    sendExpect(pipe.get(), {AgentCommandType::SetTrayPlaces, false, RECT{0, 0, 10, 10}}, false, L"sta_timeout",
               "slow STA command returned sta_timeout without blocking caller");
    sendExpect(pipe.get(), {AgentCommandType::SyncDropBars}, false, L"sta_timeout", "queued command behind slow STA task timed out and cancelled");
    std::this_thread::sleep_for(std::chrono::milliseconds(220));
    EXPECT_TRUE(slowStarted.load() == 1 && slowFinished.load() == 1 && syncCalled.load() == 0)
        << "running slow STA task completed without UAF and cancelled queued task was skipped";
    sendExpect(pipe.get(), {AgentCommandType::Ping}, true, nullptr, "host remains healthy after STA timeout");
    std::string ignored;
    SendPipeRequestOverlapped(pipe.get(), SerializeAgentCommand({AgentCommandType::Quit}), ignored, 2000);
    hostGuard.StopAndJoin();
    EXPECT_EQ(exitCode.load(), 0) << "slow STA host exited cleanly";
}

TEST(DesktopAgentTest, StalledReaderShutdownUnder500ms)
{
    const std::wstring evtPipe = UniquePipe(L"StallEvt", 30);
    {
        DesktopAgentClient client({}, DesktopAgentClientOptions{0, 0, 1, UniquePipe(L"StallEvtCmd", 30), evtPipe, false, true});
        ASSERT_TRUE(WaitUntil([&] { return client.EvtServerReady(); })) << "stalled Evt server ready";

        const winrt::handle evtCli{ConnectSameUserPipeClient(evtPipe, 2000)};
        EXPECT_TRUE(evtCli.get() != INVALID_HANDLE_VALUE && evtCli) << "stalled Evt client connected";
        if (evtCli.get() != INVALID_HANDLE_VALUE)
            WriteNoReadOverlapped(evtCli.get(), SerializeAgentEvent({AgentEventType::TraySnapshot}));
        const ULONGLONG t0 = GetTickCount64();
        client.Shutdown();
        EXPECT_LT(GetTickCount64() - t0, 500ULL) << "Evt server shuts down in < 500ms despite stalled reader";
    }

    const std::wstring cmdPipe = UniquePipe(L"StallCmd", 31);
    const winrt::handle stopEvt{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    ASSERT_TRUE(stopEvt) << "create stopEvt";
    DesktopAgentHostOptions hostOpts{cmdPipe, UniquePipe(L"StallHostEvt", 31), 5000, stopEvt.get()};
    std::atomic<int> hostExit{-1};
    StopThreadGuard hostGuard;
    hostGuard.stopEvent = stopEvt.get();
    hostGuard.th = std::thread([&] { hostExit.store(RunDesktopAgentWithOptions(GetCurrentProcessId(), 88, GetModuleHandleW(nullptr), hostOpts)); });
    const winrt::handle cmdCli{ConnectSameUserPipeClient(cmdPipe, 2000)};
    EXPECT_TRUE(cmdCli.get() != INVALID_HANDLE_VALUE && cmdCli) << "stalled Cmd client connected";
    if (cmdCli.get() != INVALID_HANDLE_VALUE)
        WriteNoReadOverlapped(cmdCli.get(), SerializeAgentCommand({AgentCommandType::Ping}));
    const ULONGLONG t1 = GetTickCount64();
    hostGuard.StopAndJoin();
    EXPECT_TRUE(hostExit.load() == 0 && GetTickCount64() - t1 < 500) << "Cmd server shuts down in < 500ms despite stalled reader";
}

TEST(DesktopAgentTest, NoReplaySyncBarsAndAckState)
{
    TraySnapshotAckState ack;
    AgentTraySnapshot snap;
    snap.icons.push_back(AgentTrayIconDto{L"k1", 0, 0, 0, 0, false, L"", L"", 0, 42, false, 0, false, 1, 1, {1, 2, 3, 4}});
    ack.RecordAck(1, snap, false);
    EXPECT_FALSE(ack.IsConfirmed(1, 42)) << "failed ack leaves unconfirmed";
    ack.RecordAck(1, snap, true);
    EXPECT_TRUE(ack.IsConfirmed(1, 42) && !ack.IsConfirmed(2, 42)) << "ack confirms imageVersion and session bump resets";

    const std::wstring cmdPipe = UniquePipe(L"MockCmd", 40);
    const std::wstring evtPipe = UniquePipe(L"MockEvt", 40);
    const DWORD selfPid = GetCurrentProcessId();
    const uint64_t gen = 999;
    std::atomic_int syncCount{0};
    std::atomic_int sendCount{0};
    std::atomic_int uncertainCount{0};

    MockCmdServer mockCmd(
        cmdPipe, selfPid, gen,
        [&](const AgentCommandMessage& cmd, AgentCommandReply& reply) -> bool {
            if (cmd.type == AgentCommandType::SyncDropBars) {
                reply.ok = (syncCount.fetch_add(1) + 1 >= 2);
            } else if (cmd.type == AgentCommandType::TraySend && cmd.key == L"icon1") {
                sendCount.fetch_add(1);
                return false; // Drop after write without replying.
            } else if (cmd.type == AgentCommandType::TraySend) {
                uncertainCount.fetch_add(1);
                reply.ok = false;
                reply.error = L"sta_timeout";
            } else {
                reply.ok = true;
            }
            return true;
        },
        true);

    DesktopAgentClient client({}, MakeLoopbackOpts(cmdPipe, evtPipe, selfPid, gen));
    ASSERT_TRUE(WaitUntil([&] { return client.Running(); })) << "mock Cmd server connected";

    const std::vector<AgentBarRect> bars{{1, RECT{0, 0, 100, 40}, true}};
    client.SyncDropBars(bars);
    client.SyncDropBars(bars);
    client.SyncDropBars(bars);
    EXPECT_EQ(syncCount.load(), 2) << "SyncDropBars retried after failure and skipped once confirmed";
    EXPECT_EQ(client.Send(L"", tray::HostAction::Left, POINT{5, 5}), HostSendStatus::NotSent) << "empty-key TraySend fails pre-write as NotSent";
    EXPECT_TRUE(client.Send(L"icon1", tray::HostAction::Left, POINT{5, 5}) == HostSendStatus::Unknown && sendCount.load() == 1)
        << "TraySend never auto-replays, and returns Unknown when server drops after write";

    // Verify TrayModel::ClickHosted skips Explorer fallback on HostSendStatus::Unknown.
    TrayModel model(nullptr, 0);
    model.SetDesktopAgent(&client);
    TrayAgentResetGuard resetGuard(&model);
    TrayIcon uncertainIcon;
    uncertainIcon.hostKey = L"test:uncertain";
    uncertainIcon.tip = L"AtriumTestShouldNotFallback";
    const DWORD beforeSynth = TrayModel::LastSyntheticInput();
    model.Click(uncertainIcon, false, RECT{0, 0, 20, 20});
    ASSERT_TRUE(WaitUntil([&] { return uncertainCount.load() > 0; }));
    model.SetDesktopAgent(nullptr); // Wait for dispatch to handle the uncertain reply.
    EXPECT_TRUE(uncertainCount.load() == 1 && TrayModel::LastSyntheticInput() == beforeSynth)
        << "ClickHosted with Unknown status does not fall back to Explorer";

    mockCmd.Stop();
    client.Shutdown();
    EXPECT_EQ(client.Send(L"icon1", tray::HostAction::Left, POINT{5, 5}), HostSendStatus::NotSent) << "TraySend returns NotSent when client is not running";
}

TEST(DesktopAgentTest, LaunchedProcessMatchAndReject)
{
    // Note: in-process loopback tests often return nullptr from spawnAgentOverride (matching ShellLaunch's ExplorerComMedium route
    // where no direct process handle exists), whereas direct ShellLaunch returns a live process handle that SpawnAndConnect must match.
    const std::wstring peerPipe = UniquePipe(L"LaunchMatch", 60);
    const winrt::handle srv{CreateSameUserNamedPipeServer(peerPipe)};
    const winrt::handle ev{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const winrt::handle quit{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    ASSERT_TRUE(srv.get() != INVALID_HANDLE_VALUE && ev && quit) << "create launch match pipe and events";
    AgentPeerIdentity selfPeer;
    {
        StopThreadGuard srvGuard;
        srvGuard.stopEvent = quit.get();
        srvGuard.th = std::thread([&] {
            OVERLAPPED ov{};
            ov.hEvent = ev.get();
            if (ConnectNamedPipeOverlapped(srv.get(), ov, quit.get())) {
                VerifyNamedPipePeerProcess(srv.get(), true, ModulePath(), false, selfPeer);
                DisconnectNamedPipe(srv.get());
            }
        });
        const winrt::handle cli{ConnectSameUserPipeClient(peerPipe, 2000, quit.get())};
        if (cli.get() != INVALID_HANDLE_VALUE && cli && srvGuard.th.joinable())
            srvGuard.th.join();
    }

    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    std::wstring exe = ModulePath();
    std::wstring cmdLine = L"\"" + exe + L"\"";
    const BOOL spawned = CreateProcessW(exe.c_str(), cmdLine.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED, nullptr, nullptr, &si, &pi);
    EXPECT_TRUE(spawned != FALSE && pi.hProcess != nullptr) << "created suspended child process for PID mismatch test";
    if (spawned) {
        CloseHandle(pi.hThread);
        ChildProcessGuard childGuard;
        childGuard.process = pi.hProcess;
        const std::wstring cmdPipe = UniquePipe(L"MismatchCmd", 61);
        const std::wstring evtPipe = UniquePipe(L"MismatchEvt", 61);
        std::atomic_int pingCount{0};
        MockCmdServer decoyCmd(
            cmdPipe, GetCurrentProcessId(), 610,
            [&](const AgentCommandMessage&, AgentCommandReply&) {
                pingCount.fetch_add(1);
                return false;
            },
            true);
        auto badOpts = MakeLoopbackOpts(cmdPipe, evtPipe, GetCurrentProcessId(), 610, 400);
        badOpts.spawnAgentOverride = [&](const std::wstring&, DWORD& errOut) -> HANDLE {
            HANDLE h = nullptr;
            errOut = 0;
            DuplicateHandle(GetCurrentProcess(), childGuard.process, GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS);
            return h;
        };
        {
            DesktopAgentClient client({}, badOpts);
            EXPECT_TRUE(WaitUntil([&] { return client.Degraded(); }, 10000) && !client.Running() && pingCount.load() == 0)
                << "SpawnAndConnect rejects Cmd pipe peer whose PID mismatches launchedHandle before Ping";
            decoyCmd.Stop();
            client.Shutdown();
        }
        childGuard.TerminateAndClose();
    }

    const std::wstring okCmdPipe = UniquePipe(L"MatchCmd", 62);
    const std::wstring okEvtPipe = UniquePipe(L"MatchEvt", 62);
    const DWORD selfPid = GetCurrentProcessId();
    MockCmdServer okCmd(okCmdPipe, selfPid, 620, [](const AgentCommandMessage&, AgentCommandReply& r) {
        r.ok = true;
        return true;
    });
    auto okOpts = MakeLoopbackOpts(okCmdPipe, okEvtPipe, selfPid, 620);
    okOpts.spawnAgentOverride = [](const std::wstring&, DWORD& errOut) -> HANDLE {
        HANDLE h = nullptr;
        errOut = 0;
        DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS);
        return h;
    };
    {
        DesktopAgentClient client({}, okOpts);
        EXPECT_TRUE(WaitUntil([&] { return client.Running(); }) && client.AgentPid() == selfPid)
            << "SpawnAndConnect accepts Cmd pipe peer matching launchedHandle";
        okCmd.Stop();
        client.Shutdown();
    }
}

TEST(DesktopAgentTest, HostSyncDropBarsFailurePropagates)
{
    const std::wstring cmdPipe = UniquePipe(L"SyncFailCmd", 70);
    const winrt::handle stopEvt{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    ASSERT_TRUE(stopEvt) << "create stopEvt";
    DesktopAgentHostOptions hostOpts{cmdPipe, UniquePipe(L"SyncFailEvt", 70), 5000, stopEvt.get(), {}, true};
    std::atomic<int> exitCode{-1};
    StopThreadGuard hostGuard;
    hostGuard.stopEvent = stopEvt.get();
    hostGuard.th = std::thread([&] { exitCode.store(RunDesktopAgentWithOptions(GetCurrentProcessId(), 700, GetModuleHandleW(nullptr), hostOpts)); });

    const winrt::handle pipe{ConnectSameUserPipeClient(cmdPipe, 3000)};
    ASSERT_TRUE(pipe.get() != INVALID_HANDLE_VALUE && pipe) << "connected to SyncDropBars failure test host";
    std::string rawReply;
    AgentCommandReply reply;
    AgentCommandMessage syncCmd{AgentCommandType::SyncDropBars, false, {}, L"", tray::HostAction::Left, {}, {}, {{1, RECT{0, 0, 100, 40}, true}}};
    EXPECT_TRUE(SendPipeRequestOverlapped(pipe.get(), SerializeAgentCommand(syncCmd), rawReply, 2000) && ValidateAndParseAgentCommandReply(rawReply, reply) &&
                !reply.ok && reply.error == L"overlay_sync_failed")
        << "SyncDropBars overlay failure propagates";
    EXPECT_TRUE(SendPipeRequestOverlapped(pipe.get(), SerializeAgentCommand({AgentCommandType::SyncDropBars}), rawReply, 2000) &&
                ValidateAndParseAgentCommandReply(rawReply, reply) && reply.ok)
        << "SyncDropBars empty succeeds";
    SendPipeRequestOverlapped(pipe.get(), SerializeAgentCommand({AgentCommandType::Quit}), rawReply, 2000);
    hostGuard.StopAndJoin();
    EXPECT_EQ(exitCode.load(), 0) << "SyncDropBars failure host exited cleanly";
}

TEST(DesktopAgentTest, HostOversizedIconAndReconnectResync)
{
    TraySnapshotAckState ack;
    HostIcon oversized;
    oversized.key = L"big:1";
    oversized.imageVersion = 777;
    oversized.image =
        std::make_shared<const IconImage>(kMaxAgentIconDimension + 1, 2, std::vector<uint8_t>(static_cast<size_t>(kMaxAgentIconDimension + 1) * 2 * 4, 0xFF));
    size_t budgetUsed = 0;
    bool deferred = false;
    const AgentTrayIconDto bigDto = BuildAgentTrayIconDto(oversized, 0, 1, 1024 * 1024, budgetUsed, ack, deferred);
    AgentTraySnapshot snap;
    snap.icons.push_back(bigDto);
    EXPECT_TRUE(bigDto.imageVersion == 0 && bigDto.pixels.empty() && !deferred && !ack.HasUnconfirmedWithEmptyPixels(1, snap))
        << "unencodable oversized icon gets imageVersion=0 and does not trigger HasUnconfirmedWithEmptyPixels loop";

    HostIcon normal;
    normal.key = L"ok:1";
    normal.imageVersion = 888;
    normal.image = std::make_shared<const IconImage>(2, 2, std::vector<uint8_t>(16, 0xAB));
    deferred = false;
    const AgentTrayIconDto deferredDto = BuildAgentTrayIconDto(normal, 0, 1, 8, budgetUsed, ack, deferred);
    EXPECT_TRUE(deferred && deferredDto.imageVersion == 888 && deferredDto.pixels.empty()) << "over-budget valid icon defers bitmap cleanly";
    deferred = false;
    const AgentTrayIconDto fitDto = BuildAgentTrayIconDto(normal, 0, 1, 64, budgetUsed, ack, deferred);
    EXPECT_TRUE(!deferred && fitDto.imageVersion == 888 && fitDto.pixels.size() == 16) << "in-budget valid icon encodes pixels";

    const std::wstring evtPipe = UniquePipe(L"ResyncEvt", 80);
    const winrt::handle stopEvt{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const winrt::handle ev{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const winrt::handle phase1Done{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const winrt::handle phase2Ready{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const winrt::handle resyncSeen{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const winrt::handle hostReady{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    ASSERT_TRUE(stopEvt && ev && phase1Done && phase2Ready && resyncSeen && hostReady) << "create resync test events";
    std::atomic_int dropAttempts{0};
    std::atomic_bool sawResyncSnapshot{false};
    StopThreadGuard mockEvtGuard;
    mockEvtGuard.stopEvent = stopEvt.get();
    mockEvtGuard.th = std::thread([&] {
        for (int i = 0; i < 2; ++i) {
            const winrt::handle srv{CreateSameUserNamedPipeServer(evtPipe)};
            OVERLAPPED ov{};
            ov.hEvent = ev.get();
            std::string raw;
            bool disc = false;
            if (srv.get() == INVALID_HANDLE_VALUE || !ConnectNamedPipeOverlapped(srv.get(), ov, stopEvt.get()))
                return;
            if (ReadPipeMessageOverlapped(srv.get(), ov, stopEvt.get(), raw, disc))
                dropAttempts.fetch_add(1);
            DisconnectNamedPipe(srv.get());
        }
        SetEvent(phase1Done.get());
        const winrt::handle srv{CreateSameUserNamedPipeServer(evtPipe)};
        OVERLAPPED ov{};
        ov.hEvent = ev.get();
        if (srv.get() == INVALID_HANDLE_VALUE)
            return;
        SetEvent(phase2Ready.get());
        if (!ConnectNamedPipeOverlapped(srv.get(), ov, stopEvt.get()))
            return;
        for (std::string raw; WaitForSingleObject(stopEvt.get(), 0) == WAIT_TIMEOUT;) {
            bool disc = false;
            AgentEventMessage evt;
            if (!ReadPipeMessageOverlapped(srv.get(), ov, stopEvt.get(), raw, disc) || !ValidateAndParseAgentEvent(raw, evt))
                break;
            if (evt.type == AgentEventType::TraySnapshot)
                sawResyncSnapshot.store(true);
            if (!WritePipeMessageOverlapped(srv.get(), ov, stopEvt.get(), SerializeAgentEventReply(AgentEventReply{true})))
                break;
            if (sawResyncSnapshot.load()) {
                SetEvent(resyncSeen.get());
                break;
            }
        }
        DisconnectNamedPipe(srv.get());
    });

    std::function<void()> pushSnap;
    DesktopAgentHostOptions hostOpts{UniquePipe(L"ResyncCmd", 80), evtPipe, 5000, stopEvt.get(), {}, false, [&](auto s, const auto&) {
                                         pushSnap = std::move(s);
                                         SetEvent(hostReady.get());
                                     }};
    std::atomic<int> hostExit{-1};
    StopThreadGuard hostGuard;
    hostGuard.stopEvent = stopEvt.get();
    hostGuard.th = std::thread([&] { hostExit.store(RunDesktopAgentWithOptions(GetCurrentProcessId(), 800, GetModuleHandleW(nullptr), hostOpts)); });
    ASSERT_EQ(WaitForSingleObject(hostReady.get(), 3000), WAIT_OBJECT_0) << "resync test host ready";
    if (pushSnap)
        pushSnap();
    EXPECT_TRUE(WaitForSingleObject(phase1Done.get(), 5000) == WAIT_OBJECT_0 && dropAttempts.load() == 2)
        << "initial TraySnapshot exhausted 2 failed Evt attempts";
    EXPECT_EQ(WaitForSingleObject(phase2Ready.get(), 3000), WAIT_OBJECT_0) << "phase 2 healthy Evt server ready";
    EXPECT_TRUE(WaitForSingleObject(resyncSeen.get(), 4000) == WAIT_OBJECT_0 && sawResyncSnapshot.load())
        << "EvtPushLoop autonomously reconnects and resyncs TraySnapshot while idle";
    mockEvtGuard.StopAndJoin();
    hostGuard.StopAndJoin();
    EXPECT_EQ(hostExit.load(), 0) << "resync test host exited cleanly";
}

TEST(DesktopAgentTest, TrayModelSendHostedNoUntrustedRelay)
{
    constexpr UINT kCallbackMsg = WM_APP + 77;
    std::atomic_int relayCount{0};
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = [](HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) -> LRESULT {
        if (msg == WM_NCCREATE)
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<const CREATESTRUCTW*>(lp)->lpCreateParams));
        auto* counter = reinterpret_cast<std::atomic_int*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == kCallbackMsg && counter)
            counter->fetch_add(1);
        return DefWindowProcW(hwnd, msg, wp, lp);
    };
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"AtriumTestNoRelayTarget";
    WindowClassGuard classGuard;
    classGuard.className = wc.lpszClassName;
    classGuard.instance = wc.hInstance;
    classGuard.registered = RegisterClassExW(&wc) != 0;

    MessageWindowGuard windowGuard;
    windowGuard.hwnd = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, &relayCount);
    ASSERT_NE(windowGuard.hwnd, nullptr) << "created message-only test window";

    const std::wstring cmdPipe = UniquePipe(L"RelayCmd", 50);
    const std::wstring evtPipe = UniquePipe(L"RelayEvt", 50);
    const DWORD selfPid = GetCurrentProcessId();
    std::atomic_int traySendObserved{0};
    MockCmdServer mockCmd(cmdPipe, selfPid, 505, [&](const AgentCommandMessage& cmd, AgentCommandReply& reply) {
        reply.ok = true;
        if (cmd.type == AgentCommandType::TraySend) {
            traySendObserved.fetch_add(1);
            reply.sendStatus = HostSendStatus::NotSent;
            reply.higherIntegrity = true;
        }
        return true;
    });

    DesktopAgentClient client({}, MakeLoopbackOpts(cmdPipe, evtPipe, selfPid, 505, 2000, true));
    ASSERT_TRUE(WaitUntil([&] { return client.Running() && client.EvtServerReady(); })) << "relay test client connected";

    AgentEventMessage snap;
    snap.type = AgentEventType::TraySnapshot;
    AgentTrayIconDto dto;
    dto.key = L"test:higher";
    dto.hwnd = reinterpret_cast<uintptr_t>(windowGuard.hwnd);
    dto.uid = 1;
    dto.callback = kCallbackMsg;
    dto.version = 4;
    dto.pid = selfPid;
    snap.snapshot.icons.push_back(dto);
    std::string evtReply;
    EXPECT_TRUE(SendNamedPipeOneShot(evtPipe, SerializeAgentEvent(snap), evtReply, 2000)) << "seeded snapshot with target hwnd";

    TrayModel model(nullptr, 0);
    model.SetDesktopAgent(&client);
    TrayAgentResetGuard resetGuard(&model);
    const HostSendStatus status = model.SendHosted(L"test:higher", tray::HostAction::Middle, POINT{5, 5}, RECT{0, 0, 20, 20});
    for (MSG msg{}; PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE);) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    EXPECT_TRUE(status == HostSendStatus::NotSent && traySendObserved.load() == 1 && relayCount.load() == 0)
        << "Core skipped blind High-token SendNotifyMessageW relay for higherIntegrity target";

    mockCmd.Stop();
    client.Shutdown();
}

TEST(DesktopAgentTest, PackageFamilyAndNearLimitSnapshot)
{
    AgentEventMessage parsed;
    const std::string hdr = R"({"evt":"tray-snapshot","yielded":false,"yieldReason":"none","icons":[{"key":"k","hwnd":"1","uid":1,"callback":1,)"
                            R"("version":4,"showTip":false,"tip":"L","exe":"c:\\a.exe","pid":1,"imageVersion":"0","hidden":false,"added":"1","flashing":false)";
    EXPECT_TRUE(ValidateAndParseAgentEvent(hdr + "}]}", parsed) && parsed.snapshot.icons[0].packageFamily.empty()) << "old JSON omits packageFamily";
    EXPECT_FALSE(ValidateAndParseAgentEvent(hdr + R"(,"packageFamily":123}]})", parsed)) << "non-string packageFamily rejected";
    AgentEventMessage fam;
    fam.type = AgentEventType::TraySnapshot;
    fam.snapshot.icons.push_back(AgentTrayIconDto{L"hwnd:1:1", 1, 1, 1, 4, false, L"", L"c:\\a.exe", 1, 0, false, 1, false});
    EXPECT_EQ(SerializeAgentEvent(fam).find("\"packageFamily\""), std::string::npos) << "empty packageFamily omitted";
    auto rt = [&](const std::wstring& pf) {
        fam.snapshot.icons[0].packageFamily = pf;
        return ValidateAndParseAgentEvent(SerializeAgentEvent(fam), parsed) && parsed.snapshot.icons[0].packageFamily == pf;
    };
    EXPECT_TRUE(rt(L"contoso.app_vnfbjjvc1q4p6")) << "packageFamily round-trips";
    EXPECT_TRUE(IsValidAgentTrayIconDto(fam.snapshot.icons[0]) && rt(std::wstring(kMaxAgentPackageFamilyLength, L'p'))) << "256 UTF-16 accepted";
    fam.snapshot.icons[0].packageFamily.assign(kMaxAgentPackageFamilyLength + 1, L'p');
    EXPECT_TRUE(!IsValidAgentTrayIconDto(fam.snapshot.icons[0]) && !ValidateAndParseAgentEvent(SerializeAgentEvent(fam), parsed)) << "257 UTF-16 rejected";
    HostIcon hostIcon;
    hostIcon.key = L"hwnd:2:1";
    hostIcon.exe = L"c:\\app.exe";
    hostIcon.packageFamily = L"contoso.app_vnfbjjvc1q4p6";
    TraySnapshotAckState ack;
    size_t budgetUsed = 0;
    bool deferred = false;
    EXPECT_EQ(BuildAgentTrayIconDto(hostIcon, 0, 1, 1024, budgetUsed, ack, deferred).packageFamily, hostIcon.packageFamily) << "dto sets packageFamily";
    AgentEventMessage bigSnap;
    bigSnap.type = AgentEventType::TraySnapshot;
    const std::vector<uint8_t> px(128ULL * 128ULL * 4ULL, 0x5A);
    auto pushIcon = [&](size_t i, const std::wstring& pf) {
        bigSnap.snapshot.icons.push_back({L"hwnd:" + std::to_wstring(i) + L":1", i + 1, 1, 1, 4, false, L"Icon", L"c:\\app.exe", static_cast<DWORD>(i + 10),
                                          i + 1, false, i, false, 128, 128, px, pf});
    };
    for (size_t i = 0; i < 23; ++i)
        pushIcon(i, L"contoso.app_vnfbjjvc1q4p6");
    const std::string nearRaw = SerializeAgentEvent(bigSnap);
    EXPECT_TRUE(nearRaw.size() > 1900 * 1024 && nearRaw.size() <= kMaxAgentMessageBytes && ValidateAndParseAgentEvent(nearRaw, parsed) &&
                parsed.snapshot.icons.size() == 23 && parsed.snapshot.icons[22].pixels == px)
        << "near-2MiB snapshot round-trips";
    pushIcon(23, L"");
    EXPECT_TRUE(SerializeAgentEvent(bigSnap).size() > kMaxAgentMessageBytes && !ValidateAndParseAgentEvent(SerializeAgentEvent(bigSnap), parsed))
        << "snapshot > 2 MiB rejected";
}

} // namespace
