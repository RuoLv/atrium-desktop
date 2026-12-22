#include "settings.h"
#include "shell/desktop_agent_client.h"
#include "shell/game_pause.h"
#include "shell/desktop_agent_host.h"
#include "shell/desktop_agent_ipc.h"
#include "shell/tray_model.h"
#include "win32_path.h"

#include <gtest/gtest.h>
#include <windows.h>
#include <shellapi.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/base.h>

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
    return L"\\\\.\\pipe\\Atrium.DesktopAgent.Races." + std::wstring(tag) + L"." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(suffix);
}

template<class Pred> bool WaitUntil(Pred&& pred, DWORD timeoutMs = 4000)
{
    for (const ULONGLONG deadline = GetTickCount64() + timeoutMs; GetTickCount64() < deadline;) {
        if (pred())
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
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

void ServeLostReplySession(const std::wstring& cmdPipe, HANDLE ev, HANDLE stop, DWORD selfPid, uint64_t gen, std::atomic_int& dropFirstHosting,
                           std::atomic_int& dropFirstBars, std::atomic_int& sawDisableHosting, std::atomic_int& sawClearBars)
{
    const winrt::handle srv{CreateSameUserNamedPipeServer(cmdPipe)};
    OVERLAPPED ov{};
    ov.hEvent = ev;
    if (srv.get() == INVALID_HANDLE_VALUE || !ConnectNamedPipeOverlapped(srv.get(), ov, stop))
        return;
    while (WaitForSingleObject(stop, 0) == WAIT_TIMEOUT) {
        std::string raw;
        bool disc = false;
        AgentCommandMessage cmd;
        if (!ReadPipeMessageOverlapped(srv.get(), ov, stop, raw, disc) || !ValidateAndParseAgentCommand(raw, cmd))
            break;
        if (cmd.type == AgentCommandType::SetTrayHosting && cmd.hosting && dropFirstHosting.load() > 0 && dropFirstHosting.fetch_sub(1) > 0)
            break;
        if (cmd.type == AgentCommandType::SyncDropBars && !cmd.bars.empty() && dropFirstBars.load() > 0 && dropFirstBars.fetch_sub(1) > 0)
            break;
        if (cmd.type == AgentCommandType::SetTrayHosting && !cmd.hosting)
            sawDisableHosting.fetch_add(1);
        if (cmd.type == AgentCommandType::SyncDropBars && cmd.bars.empty())
            sawClearBars.fetch_add(1);
        AgentCommandReply r{true, selfPid, gen};
        if (!WritePipeMessageOverlapped(srv.get(), ov, stop, SerializeAgentCommandReply(r)) || cmd.type == AgentCommandType::Quit)
            break;
    }
    DisconnectNamedPipe(srv.get());
}

TEST(DesktopAgentRacesTest, ReplayDoesNotOverwriteNewerHostingAndAnchor)
{
    const std::wstring cmdPipe = UniquePipe(L"OrderCmd", 2);
    const std::wstring evtPipe = UniquePipe(L"OrderEvt", 2);
    const DWORD selfPid = GetCurrentProcessId();
    constexpr uint64_t kGen = 502;
    const RECT anchorA{0, 0, 100, 40};
    const RECT anchorB{20, 40, 220, 80};
    const winrt::handle stop{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const winrt::handle ev{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const winrt::handle replayHostingStarted{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const winrt::handle allowReplayContinue{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    ASSERT_TRUE(stop && ev && replayHostingStarted && allowReplayContinue) << "create replay order events";

    std::mutex mu;
    std::vector<bool> observedHosting;
    std::vector<RECT> observedAnchors;
    std::atomic_int hostingCount{0};

    StopThreadGuard mockSrvGuard;
    mockSrvGuard.stopEvent = stop.get();
    mockSrvGuard.th = std::thread([&] {
        const winrt::handle srv{CreateSameUserNamedPipeServer(cmdPipe)};
        OVERLAPPED ov{};
        ov.hEvent = ev.get();
        if (srv.get() == INVALID_HANDLE_VALUE || !ConnectNamedPipeOverlapped(srv.get(), ov, stop.get()))
            return;
        while (WaitForSingleObject(stop.get(), 0) == WAIT_TIMEOUT) {
            std::string raw;
            bool disc = false;
            AgentCommandMessage cmd;
            if (!ReadPipeMessageOverlapped(srv.get(), ov, stop.get(), raw, disc) || !ValidateAndParseAgentCommand(raw, cmd))
                break;
            AgentCommandReply r{true, selfPid, kGen};
            if (cmd.type == AgentCommandType::SetTrayHosting) {
                if (hostingCount.fetch_add(1) == 0) {
                    SetEvent(replayHostingStarted.get());
                    WaitForSingleObject(allowReplayContinue.get(), 3000);
                }
                std::lock_guard lock(mu);
                observedHosting.push_back(cmd.hosting);
            } else if (cmd.type == AgentCommandType::SetTrayPlaces) {
                std::lock_guard lock(mu);
                observedAnchors.push_back(cmd.anchor);
            }
            if (!WritePipeMessageOverlapped(srv.get(), ov, stop.get(), SerializeAgentCommandReply(r)) || cmd.type == AgentCommandType::Quit)
                break;
        }
        DisconnectNamedPipe(srv.get());
    });

    DesktopAgentClientOptions opts{0,
                                   selfPid,
                                   kGen,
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
    {
        DesktopAgentClient client({}, opts);
        EventSetGuard allowContinueGuard(allowReplayContinue.get());
        client.SetTrayHosting(true);
        client.SetPlaces(anchorA);
        ASSERT_EQ(WaitForSingleObject(replayHostingStarted.get(), 4000), WAIT_OBJECT_0) << "ReplayDesiredState started SetTrayHosting(true)";

        {
            std::jthread uiThread([&] {
                client.SetTrayHosting(false);
                client.SetPlaces(anchorB);
            });
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            SetEvent(allowReplayContinue.get());
        }

        EXPECT_TRUE(WaitUntil(
            [&] {
                std::lock_guard lock(mu);
                return observedHosting.size() >= 2 && !observedAnchors.empty() && !client.Hosting() && EqualRect(&observedAnchors.back(), &anchorB);
            },
            4000))
            << "server converged to newer SetTrayHosting(false) and anchorB";
        {
            std::lock_guard lock(mu);
            EXPECT_TRUE(!observedHosting.empty() && !observedHosting.back()) << "replay hosting=true never overwrote live hosting=false";
            EXPECT_TRUE(!observedAnchors.empty() && EqualRect(&observedAnchors.back(), &anchorB)) << "replay anchorA never overwrote live anchorB";
        }
        SetEvent(stop.get());
        client.Shutdown();
    }
}

TEST(DesktopAgentRacesTest, LostReplyDoesNotSkipDisableOrClear)
{
    const std::wstring cmdPipe = UniquePipe(L"LostReplyCmd", 4);
    const std::wstring evtPipe = UniquePipe(L"LostReplyEvt", 4);
    const DWORD selfPid = GetCurrentProcessId();
    constexpr uint64_t kGen = 504;
    const winrt::handle stop{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const winrt::handle ev{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    ASSERT_TRUE(stop && ev) << "create lost-reply events";
    std::atomic_int dropFirstHosting{2};
    std::atomic_int dropFirstBars{2};
    std::atomic_int sawDisableHosting{0};
    std::atomic_int sawClearBars{0};

    StopThreadGuard mockSrvGuard;
    mockSrvGuard.stopEvent = stop.get();
    mockSrvGuard.th = std::thread([&] {
        for (int pass = 0; pass < 8 && WaitForSingleObject(stop.get(), 0) == WAIT_TIMEOUT; ++pass)
            ServeLostReplySession(cmdPipe, ev.get(), stop.get(), selfPid, kGen, dropFirstHosting, dropFirstBars, sawDisableHosting, sawClearBars);
    });

    DesktopAgentClientOptions opts{0,
                                   selfPid,
                                   kGen,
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
    {
        DesktopAgentClient client({}, opts);
        ASSERT_TRUE(WaitUntil([&] { return client.Running(); }, 4000)) << "lost-reply mock client connected";
        client.SetTrayHosting(true);
        client.SetTrayHosting(false);
        client.SyncDropBars({{1, RECT{0, 0, 80, 30}, true}});
        client.SyncDropBars({});
        EXPECT_GE(sawDisableHosting.load(), 1) << "SetTrayHosting(false) was sent after unconfirmed SetTrayHosting(true)";
        EXPECT_GE(sawClearBars.load(), 1) << "empty SyncDropBars was sent after unconfirmed non-empty SyncDropBars";
        SetEvent(stop.get());
        client.Shutdown();
    }
}

TEST(DesktopAgentRacesTest, HostPersistsAnchorAcrossTrayHostToggle)
{
    const std::wstring cmdPipe = UniquePipe(L"AnchorCmd", 5);
    const std::wstring evtPipe = UniquePipe(L"AnchorEvt", 5);
    const winrt::handle stop{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    ASSERT_TRUE(stop) << "create anchor stop event";
    const RECT anchor{120, 800, 420, 840};
    std::mutex mu;
    std::vector<RECT> appliedAnchors;

    DesktopAgentHostOptions opts{cmdPipe, evtPipe, 5000, stop.get()};
    opts.onAnchorAppliedForTest = [&](RECT r) {
        std::lock_guard lock(mu);
        appliedAnchors.push_back(r);
    };
    std::atomic<int> hostExit{-1};
    StopThreadGuard hostGuard;
    hostGuard.stopEvent = stop.get();
    hostGuard.th = std::thread([&] { hostExit.store(RunDesktopAgentWithOptions(GetCurrentProcessId(), 505, GetModuleHandleW(nullptr), opts)); });

    const winrt::handle pipe{ConnectSameUserPipeClient(cmdPipe, 3000, stop.get())};
    ASSERT_TRUE(pipe.get() != INVALID_HANDLE_VALUE && pipe) << "connected to anchor persistence test host";
    std::string rawReply;
    AgentCommandReply reply;
    const auto sendCmd = [&](const AgentCommandMessage& c) {
        return SendPipeRequestOverlapped(pipe.get(), SerializeAgentCommand(c), rawReply, 2000) && ValidateAndParseAgentCommandReply(rawReply, reply) &&
               reply.ok;
    };
    EXPECT_TRUE(sendCmd(AgentCommandMessage{AgentCommandType::SetTrayPlaces, false, anchor})) << "SetTrayPlaces before TrayHost created succeeded";
    EXPECT_TRUE(sendCmd(AgentCommandMessage{AgentCommandType::SetTrayHosting, true})) << "SetTrayHosting(true) #1 succeeded";
    EXPECT_TRUE(sendCmd(AgentCommandMessage{AgentCommandType::SetTrayHosting, false})) << "SetTrayHosting(false) succeeded";
    EXPECT_TRUE(sendCmd(AgentCommandMessage{AgentCommandType::SetTrayHosting, true})) << "SetTrayHosting(true) #2 succeeded";
    {
        std::lock_guard lock(mu);
        EXPECT_TRUE(appliedAnchors.size() == 2 && EqualRect(appliedAnchors.data(), &anchor) && EqualRect(&appliedAnchors[1], &anchor))
            << "stored tray anchor applied on initial TrayHost creation and re-applied after toggle";
    }
    sendCmd(AgentCommandMessage{AgentCommandType::Quit});
    hostGuard.StopAndJoin();
    EXPECT_EQ(hostExit.load(), 0) << "anchor persistence host exited cleanly";
}

TEST(DesktopAgentRacesTest, FailedTrayHostStartReturnsNotOkAndRetries)
{
    {
        const std::wstring cmdPipe = UniquePipe(L"HostFailCmd", 6);
        const std::wstring evtPipe = UniquePipe(L"HostFailEvt", 6);
        const winrt::handle stop{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        ASSERT_TRUE(stop) << "create HostFail stop event";
        DesktopAgentHostOptions failOpts{cmdPipe, evtPipe, 5000, stop.get()};
        failOpts.failTrayHostStartForTest = true;
        std::atomic<int> hostExit{-1};
        StopThreadGuard hostGuard;
        hostGuard.stopEvent = stop.get();
        hostGuard.th = std::thread([&] { hostExit.store(RunDesktopAgentWithOptions(GetCurrentProcessId(), 506, GetModuleHandleW(nullptr), failOpts)); });
        const winrt::handle pipe{ConnectSameUserPipeClient(cmdPipe, 3000, stop.get())};
        EXPECT_TRUE(pipe.get() != INVALID_HANDLE_VALUE && pipe) << "connected to failTrayHostStartForTest host";
        if (pipe.get() != INVALID_HANDLE_VALUE) {
            std::string rawReply;
            AgentCommandReply reply;
            EXPECT_TRUE(
                SendPipeRequestOverlapped(pipe.get(), SerializeAgentCommand(AgentCommandMessage{AgentCommandType::SetTrayHosting, true}), rawReply, 2000) &&
                ValidateAndParseAgentCommandReply(rawReply, reply) && !reply.ok && reply.error == L"tray_host_start_failed")
                << "failed TrayHost start replies ok=false with tray_host_start_failed";
            SendPipeRequestOverlapped(pipe.get(), SerializeAgentCommand(AgentCommandMessage{AgentCommandType::Quit}), rawReply, 2000);
        }
        hostGuard.StopAndJoin();
        EXPECT_EQ(hostExit.load(), 0) << "failTrayHostStartForTest host exited cleanly";
    }

    const std::wstring mCmd = UniquePipe(L"RetryHostCmd", 7);
    const std::wstring mEvt = UniquePipe(L"RetryHostEvt", 7);
    const DWORD selfPid = GetCurrentProcessId();
    constexpr uint64_t kGen = 507;
    const winrt::handle mStop{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const winrt::handle mEv{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    ASSERT_TRUE(mStop && mEv) << "create retry host events";
    std::atomic_int hostingOnCalls{0};
    std::atomic_int hostingOffCalls{0};
    StopThreadGuard mockSrvGuard;
    mockSrvGuard.stopEvent = mStop.get();
    mockSrvGuard.th = std::thread([&] {
        const winrt::handle srv{CreateSameUserNamedPipeServer(mCmd)};
        OVERLAPPED ov{};
        ov.hEvent = mEv.get();
        if (srv.get() == INVALID_HANDLE_VALUE || !ConnectNamedPipeOverlapped(srv.get(), ov, mStop.get()))
            return;
        while (WaitForSingleObject(mStop.get(), 0) == WAIT_TIMEOUT) {
            std::string raw;
            bool disc = false;
            AgentCommandMessage cmd;
            if (!ReadPipeMessageOverlapped(srv.get(), ov, mStop.get(), raw, disc) || !ValidateAndParseAgentCommand(raw, cmd))
                break;
            AgentCommandReply r{true, selfPid, kGen};
            if (cmd.type == AgentCommandType::SetTrayHosting) {
                if (cmd.hosting && hostingOnCalls.fetch_add(1) == 0) {
                    r.ok = false;
                    r.error = L"tray_host_start_failed";
                } else if (!cmd.hosting && hostingOffCalls.fetch_add(1) == 0) {
                    r.ok = false;
                    r.error = L"tray_host_stop_failed";
                }
            }
            if (!WritePipeMessageOverlapped(srv.get(), ov, mStop.get(), SerializeAgentCommandReply(r)) || cmd.type == AgentCommandType::Quit)
                break;
        }
        DisconnectNamedPipe(srv.get());
    });
    DesktopAgentClientOptions cOpts{0,
                                    selfPid,
                                    kGen,
                                    mCmd,
                                    mEvt,
                                    true,
                                    false,
                                    true,
                                    [](const std::wstring&, DWORD& e) -> HANDLE {
                                        e = 0;
                                        return nullptr;
                                    },
                                    3000};
    {
        DesktopAgentClient client({}, cOpts);
        TrayModel tray(nullptr, 0);
        tray.SetDesktopAgent(&client);
        TrayAgentResetGuard resetGuard(&tray);
        ASSERT_TRUE(WaitUntil([&] { return client.Running(); }, 4000)) << "retry-hosting client connected";

        EXPECT_TRUE(ApplyTrayHostSetting(&tray, true)) << "first ApplyTrayHostSetting(true) sends command";
        EXPECT_TRUE(hostingOnCalls.load() == 1 && !tray.Hosting() && !tray.HostingSynced(true) && !client.Hosting())
            << "failed start leaves tray hosting unconfirmed and Hosting() false";

        EXPECT_TRUE(ApplyTrayHostSetting(&tray, true)) << "re-applying identical trayHost=true retries after failure";
        EXPECT_TRUE(hostingOnCalls.load() == 2 && tray.Hosting() && tray.HostingSynced(true) && client.Hosting())
            << "retry via ApplyTrayHostSetting succeeds and confirms hosting";

        EXPECT_TRUE(!ApplyTrayHostSetting(&tray, true) && hostingOnCalls.load() == 2) << "confirmed trayHost=true skips duplicate ApplyTrayHostSetting";

        EXPECT_TRUE(ApplyTrayHostSetting(&tray, false)) << "first ApplyTrayHostSetting(false) sends disable";
        EXPECT_TRUE(hostingOffCalls.load() == 1 && !tray.Hosting() && !tray.HostingSynced(false)) << "failed disable stays unconfirmed";

        EXPECT_TRUE(ApplyTrayHostSetting(&tray, false)) << "re-applying identical trayHost=false retries after failure";
        EXPECT_TRUE(hostingOffCalls.load() == 2 && !tray.Hosting() && tray.HostingSynced(false)) << "retry disable confirms";

        EXPECT_TRUE(!ApplyTrayHostSetting(&tray, false) && hostingOffCalls.load() == 2) << "confirmed trayHost=false skips duplicate ApplyTrayHostSetting";

        SetEvent(mStop.get());
        client.Shutdown();
    }
}

TEST(DesktopAgentRacesTest, ProducerSnapshotSanitizesOverlongIdentityAndEnforcesWireBudget)
{
    HostIcon badEmptyKey;
    badEmptyKey.key = L"";
    badEmptyKey.tip = L"empty-key";

    HostIcon badLongKey;
    badLongKey.key = std::wstring(kMaxAgentPathLength + 5, L'k');
    badLongKey.tip = L"long-key";

    HostIcon overlongMeta;
    overlongMeta.key = L"hwnd:10:1";
    overlongMeta.hwnd = reinterpret_cast<HWND>(10);
    overlongMeta.uid = 1;
    overlongMeta.pid = 1001;
    overlongMeta.exe = std::wstring(kMaxAgentPathLength + 10, L'e');
    overlongMeta.tip = std::wstring(kMaxAgentPathLength + 10, L't');
    overlongMeta.packageFamily = std::wstring(kMaxAgentPackageFamilyLength + 10, L'f');
    overlongMeta.image = std::make_shared<const IconImage>(IconImage::FromBgra(2, 2, std::vector<uint8_t>(16, 0x7F)));
    overlongMeta.imageVersion = 11;
    overlongMeta.imageIsFallback = true;

    TraySnapshotAckState ackState;
    bool deferred = false;
    const AgentEventMessage sanitized = BuildAgentTraySnapshotEvent({badEmptyKey, badLongKey, overlongMeta}, false, TrayHostYieldReason::None, GetTickCount64(),
                                                                    1, 1300 * 1024, ackState, deferred);
    ASSERT_TRUE(!deferred && sanitized.snapshot.icons.size() == 1) << "BuildAgentTraySnapshotEvent drops empty/overlong keys";
    const auto& dto = sanitized.snapshot.icons[0];
    EXPECT_TRUE(dto.exe.empty() && dto.tip.empty() && dto.packageFamily.empty() && dto.imageIsFallback)
        << "overlong optional exe/tip/packageFamily omitted rather than truncated and imageIsFallback preserved";
    AgentEventMessage roundTripped;
    const std::string wire = SerializeAgentEvent(sanitized);
    EXPECT_TRUE(wire.size() <= kMaxAgentMessageBytes && ValidateAndParseAgentEvent(wire, roundTripped) && roundTripped.snapshot.icons.size() == 1 &&
                roundTripped.snapshot.icons[0].imageIsFallback)
        << "sanitized snapshot round-trips through wire parser with imageIsFallback";

    std::string badTypeWire = wire;
    const size_t fbPos = badTypeWire.find("\"imageIsFallback\":true");
    EXPECT_NE(fbPos, std::string::npos) << "imageIsFallback serialized on wire when true";
    if (fbPos != std::string::npos) {
        badTypeWire.replace(fbPos, 22, R"("imageIsFallback":"yes")");
        AgentEventMessage badParsed;
        EXPECT_FALSE(ValidateAndParseAgentEvent(badTypeWire, badParsed)) << "JsonToTrayIcon rejects non-boolean imageIsFallback";
    }

    // Multi-icon UTF-8-heavy snapshot exceeding 2 MiB: pass 1 sheds backmost bitmaps to fit wire budget,
    // and pass 2 completes remaining bitmaps once pass 1 icons are ACKed.
    std::vector<HostIcon> heavy;
    const auto px = std::make_shared<const IconImage>(IconImage::FromBgra(256, 256, std::vector<uint8_t>(256 * 256 * 4, 0xAB)));
    for (int i = 0; i < 6; ++i) {
        HostIcon ic;
        ic.key = L"hwnd:" + std::to_wstring(100 + i) + L":1";
        ic.hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(100 + i));
        ic.uid = 1;
        ic.pid = 2000 + static_cast<DWORD>(i);
        ic.tip = std::wstring(3000, L'中');
        ic.exe = L"c:\\app\\heavy" + std::to_wstring(i) + L".exe";
        ic.image = px;
        ic.imageVersion = 100 + static_cast<uint64_t>(i);
        heavy.push_back(std::move(ic));
    }
    ackState.Reset();
    bool pass1Deferred = false;
    const AgentEventMessage pass1 =
        BuildAgentTraySnapshotEvent(heavy, false, TrayHostYieldReason::None, GetTickCount64(), 77, 10 * 1024 * 1024, ackState, pass1Deferred);
    const std::string pass1Wire = SerializeAgentEvent(pass1);
    AgentEventMessage pass1Parsed;
    EXPECT_TRUE(pass1Deferred && pass1Wire.size() <= kMaxAgentMessageBytes && ValidateAndParseAgentEvent(pass1Wire, pass1Parsed))
        << "UTF-8-heavy multi-icon snapshot >2 MiB sheds bitmaps to stay within wire budget";
    ackState.RecordAck(77, pass1.snapshot, true);
    EXPECT_TRUE(ackState.HasUnconfirmedWithEmptyPixels(77, pass1.snapshot)) << "pass 1 leaves deferred icons unconfirmed";

    bool pass2Deferred = false;
    const AgentEventMessage pass2 =
        BuildAgentTraySnapshotEvent(heavy, false, TrayHostYieldReason::None, GetTickCount64(), 77, 10 * 1024 * 1024, ackState, pass2Deferred);
    const std::string pass2Wire = SerializeAgentEvent(pass2);
    EXPECT_TRUE(!pass2Deferred && pass2Wire.size() <= kMaxAgentMessageBytes && !pass2.snapshot.icons.back().pixels.empty())
        << "pass 2 delivers remaining deferred bitmaps within wire budget";
    ackState.RecordAck(77, pass2.snapshot, true);
    EXPECT_FALSE(ackState.HasUnconfirmedWithEmptyPixels(77, pass2.snapshot)) << "all heavy icons confirmed after pass 2";
}

TEST(DesktopAgentRacesTest, OpenExistingSkipsUntrustedBorrowedIdentity)
{
    const std::wstring cmdPipe = UniquePipe(L"OpenExistCmd", 8);
    const std::wstring evtPipe = UniquePipe(L"OpenExistEvt", 8);
    const DWORD selfPid = GetCurrentProcessId();
    constexpr uint64_t kGen = 508;
    const winrt::handle stop{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const winrt::handle ev{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    ASSERT_TRUE(stop && ev) << "create open-existing events";
    std::atomic_int traySendCount{0};
    StopThreadGuard mockSrvGuard;
    mockSrvGuard.stopEvent = stop.get();
    mockSrvGuard.th = std::thread([&] {
        const winrt::handle srv{CreateSameUserNamedPipeServer(cmdPipe)};
        OVERLAPPED ov{};
        ov.hEvent = ev.get();
        if (srv.get() == INVALID_HANDLE_VALUE || !ConnectNamedPipeOverlapped(srv.get(), ov, stop.get()))
            return;
        while (WaitForSingleObject(stop.get(), 0) == WAIT_TIMEOUT) {
            std::string raw;
            bool disc = false;
            AgentCommandMessage cmd;
            if (!ReadPipeMessageOverlapped(srv.get(), ov, stop.get(), raw, disc) || !ValidateAndParseAgentCommand(raw, cmd))
                break;
            if (cmd.type == AgentCommandType::TraySend)
                traySendCount.fetch_add(1);
            AgentCommandReply r{true, selfPid, kGen, HostSendStatus::Sent};
            if (!WritePipeMessageOverlapped(srv.get(), ov, stop.get(), SerializeAgentCommandReply(r)) || cmd.type == AgentCommandType::Quit)
                break;
        }
        DisconnectNamedPipe(srv.get());
    });
    DesktopAgentClientOptions opts{0,
                                   selfPid,
                                   kGen,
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
    {
        DesktopAgentClient client({}, opts);
        TrayModel tray(nullptr, 0);
        tray.SetDesktopAgent(&client);
        TrayAgentResetGuard resetGuard(&tray);
        ASSERT_TRUE(WaitUntil([&] { return client.Running(); }, 4000)) << "open-existing mock client connected";

        TrayIcon borrowed;
        borrowed.exe = L"c:\\atrium-test\\untrusted_test_app.exe";
        borrowed.hostKey = L"hwnd:10:1";
        borrowed.pid = 4242;
        borrowed.trustedIdentity = false;
        tray.SetSnapshotForTest({borrowed});
        EXPECT_TRUE(!tray.OpenExisting(borrowed.exe) && traySendCount.load() == 0)
            << "OpenExisting skips untrusted borrowed identity and sends 0 tray-send RPCs";

        borrowed.trustedIdentity = true;
        tray.SetSnapshotForTest({borrowed});
        ASSERT_TRUE(tray.OpenExisting(borrowed.exe));
        ASSERT_TRUE(WaitUntil([&] { return traySendCount.load() > 0; }));
        tray.SetDesktopAgent(nullptr);
        EXPECT_EQ(traySendCount.load(), 1) << "OpenExisting routes trusted identity to OpenIcon and sends 1 tray-send RPC";

        SetEvent(stop.get());
        client.Shutdown();
    }
}

} // namespace

int main(int argc, char** argv)
{
    struct MtaGuard {
        MtaGuard() { winrt::init_apartment(winrt::apartment_type::multi_threaded); }
        ~MtaGuard() { winrt::uninit_apartment(); }
        MtaGuard(const MtaGuard&) = delete;
        MtaGuard& operator=(const MtaGuard&) = delete;
    } mta;

    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
