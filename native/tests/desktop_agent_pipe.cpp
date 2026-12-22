#include "lifecycle_server.h"
#include "settings.h"
#include "settings_server.h"
#include "shell/desktop_agent_client.h"
#include "shell/desktop_agent_host.h"
#include "shell/desktop_agent_ipc.h"
#include "shell/pipe_io.h"
#include "win32_path.h"

#include <gtest/gtest.h>
#include <windows.h>
#include <objbase.h>
#include <shlobj.h>

#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/base.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace atrium;

namespace {

namespace fs = std::filesystem;
namespace json = winrt::Windows::Data::Json;

std::wstring UniquePipe(const wchar_t* tag, uint64_t suffix)
{
    return L"\\\\.\\pipe\\Atrium.DesktopAgent.PipeTest." + std::wstring(tag) + L"." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(suffix);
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

struct TempFileGuard {
    fs::path path;
    explicit TempFileGuard(fs::path p) : path(std::move(p))
    {
        std::error_code ec;
        fs::remove(path, ec);
    }
    ~TempFileGuard()
    {
        std::error_code ec;
        fs::remove(path, ec);
    }
    TempFileGuard(const TempFileGuard&) = delete;
    TempFileGuard& operator=(const TempFileGuard&) = delete;
};

struct CoTaskMemGuard {
    PWSTR ptr = nullptr;
    ~CoTaskMemGuard()
    {
        if (ptr)
            CoTaskMemFree(ptr);
    }
    CoTaskMemGuard() = default;
    CoTaskMemGuard(const CoTaskMemGuard&) = delete;
    CoTaskMemGuard& operator=(const CoTaskMemGuard&) = delete;
};

std::vector<uint8_t> MakePatternBytes(size_t count, uint8_t seed)
{
    std::vector<uint8_t> out(count);
    for (size_t i = 0; i < count; ++i)
        out[i] = static_cast<uint8_t>((i * 37 + seed) & 0xFF);
    return out;
}

std::string MakeAsciiPayload(size_t count, char base)
{
    std::string out(count, base);
    for (size_t i = 0; i < count; ++i)
        out[i] = static_cast<char>(base + static_cast<char>(i % 23));
    return out;
}

std::string WideToUtf8(const std::wstring& w)
{
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(const std::string& s)
{
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string MakePinsSettingsRequest(const wchar_t* op, int pinCount, size_t pathLen, double height)
{
    json::JsonArray pins;
    const std::wstring longPath(pathLen, L'p');
    for (int i = 0; i < pinCount; ++i) {
        json::JsonObject p;
        p.SetNamedValue(L"name", json::JsonValue::CreateStringValue(L"App"));
        p.SetNamedValue(L"path", json::JsonValue::CreateStringValue(longPath));
        pins.Append(p);
    }
    json::JsonObject settingsObj;
    json::JsonObject reqObj;
    settingsObj.SetNamedValue(L"height", json::JsonValue::CreateNumberValue(height));
    settingsObj.SetNamedValue(L"pins", pins);
    reqObj.SetNamedValue(L"op", json::JsonValue::CreateStringValue(op));
    reqObj.SetNamedValue(L"settings", settingsObj);
    return WideToUtf8(std::wstring(reqObj.Stringify()));
}

HostIcon MakeHostIcon(const std::wstring& key, int dim, uint64_t imageVer, uint64_t added, const std::wstring& tip, const std::wstring& exe,
                      const std::wstring& fam)
{
    HostIcon ic;
    ic.key = key;
    ic.hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1000 + added));
    ic.uid = static_cast<UINT>(added);
    ic.pid = 2000 + static_cast<DWORD>(added);
    ic.tip = tip;
    ic.exe = exe;
    ic.packageFamily = fam;
    ic.imageVersion = imageVer;
    ic.added = added;
    if (dim > 0)
        ic.image = std::make_shared<const IconImage>(dim, dim, MakePatternBytes(static_cast<size_t>(dim) * static_cast<size_t>(dim) * 4, 7));
    return ic;
}

int TortureConnectAndClose(const std::wstring& pipeName, int cycles, bool& sawFileNotFoundOut)
{
    sawFileNotFoundOut = false;
    int opened = 0;
    for (int i = 0; i < cycles; ++i) {
        HANDLE h = INVALID_HANDLE_VALUE;
        for (int retry = 0; retry < 40; ++retry) {
            h = CreateFileW(pipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                            FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
            if (h != INVALID_HANDLE_VALUE)
                break;
            const DWORD err = GetLastError();
            if (err == ERROR_FILE_NOT_FOUND) {
                sawFileNotFoundOut = true;
                break;
            }
            if (err != ERROR_PIPE_BUSY)
                break;
            WaitNamedPipeW(pipeName.c_str(), 50);
        }
        if (h != INVALID_HANDLE_VALUE) {
            ++opened;
            CloseHandle(h);
        }
    }
    return opened;
}

DesktopAgentClientOptions MakeTestEvtClientOptions(const std::wstring& evtPipe)
{
    DesktopAgentClientOptions opts;
    opts.corePid = GetCurrentProcessId();
    opts.generation = 1;
    opts.evtPipeOverride = evtPipe;
    opts.launchSupervisor = false;
    opts.allowUnboundTestEvtPeer = true;
    opts.allowSameProcessPeer = true;
    opts.allowElevatedTestPeer = true;
    return opts;
}

template<class Handler> std::thread StartMockEvtServer(const std::wstring& evtPipe, HANDLE stop, HANDLE ready, Handler onMessage)
{
    return std::thread([evtPipe, stop, ready, onMessage = std::move(onMessage)]() mutable {
        const winrt::handle srv{CreateSameUserNamedPipeServer(evtPipe)};
        const winrt::handle ev{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        if (srv.get() == INVALID_HANDLE_VALUE || !ev)
            return;
        SetEvent(ready);
        OVERLAPPED ov{};
        ov.hEvent = ev.get();
        while (WaitForSingleObject(stop, 0) == WAIT_TIMEOUT) {
            if (ConnectPipeOverlapped(srv.get(), ov, stop) != PipeConnectResult::Connected)
                continue;
            PipeDisconnectGuard guard{srv.get()};
            while (WaitForSingleObject(stop, 0) == WAIT_TIMEOUT) {
                std::string raw;
                bool disc = false;
                if (!ReadPipeMessageOverlappedTimed(srv.get(), ov, stop, INFINITE, 32 * 1024, kMaxAgentMessageBytes, raw, disc))
                    break;
                const std::string reply = onMessage(raw);
                if (!WritePipeMessageOverlappedTimed(srv.get(), ov, stop, 2000, kMaxAgentMessageBytes, reply))
                    break;
            }
        }
    });
}

template<class Fn> std::thread StartSinglePipeServer(const std::wstring& pipeName, HANDLE quit, HANDLE ready, Fn fn)
{
    return std::thread([pipeName, quit, ready, fn = std::move(fn)]() mutable {
        const winrt::handle srv{CreateSameUserNamedPipeServer(pipeName, 64 * 1024)};
        const winrt::handle ev{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        if (srv.get() == INVALID_HANDLE_VALUE || !ev)
            return;
        SetEvent(ready);
        OVERLAPPED ov{};
        ov.hEvent = ev.get();
        if (ConnectPipeOverlapped(srv.get(), ov, quit) != PipeConnectResult::Connected)
            return;
        PipeDisconnectGuard guard{srv.get()};
        fn(srv.get(), ov);
    });
}

void RunQuitReplyCase(bool delayedRead, uint64_t suffix)
{
    const std::wstring cmdPipe = UniquePipe(L"QuitReplyCmd", suffix);
    const std::wstring evtPipe = UniquePipe(L"QuitReplyEvt", suffix);
    const winrt::handle stop{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const winrt::handle hostReady{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    ASSERT_TRUE(stop && hostReady) << "create QuitReply events";
    DesktopAgentHostOptions opts;
    opts.cmdPipeOverride = cmdPipe;
    opts.evtPipeOverride = evtPipe;
    opts.stopEvent = stop.get();
    opts.onReadyForTest = [&](const auto&, const auto&) { SetEvent(hostReady.get()); };
    std::atomic<int> exitCode{-1};
    StopThreadGuard hostGuard;
    hostGuard.stopEvent = stop.get();
    hostGuard.th = std::thread([&] { exitCode.store(RunDesktopAgentWithOptions(GetCurrentProcessId(), 704 + suffix, GetModuleHandleW(nullptr), opts)); });
    ASSERT_EQ(WaitForSingleObject(hostReady.get(), 4000), WAIT_OBJECT_0) << (delayedRead ? "Quit delayed host ready" : "Quit unresponsive host ready");

    const winrt::handle cli{ConnectSameUserPipeClient(cmdPipe, 3000, stop.get())};
    const winrt::handle ev{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    ASSERT_TRUE(cli.get() != INVALID_HANDLE_VALUE && cli && ev) << (delayedRead ? "Quit delayed client connected" : "Quit unresponsive client connected");
    OVERLAPPED ov{};
    ov.hEvent = ev.get();
    EXPECT_TRUE(WritePipeMessageOverlappedTimed(cli.get(), ov, stop.get(), 2000, kMaxAgentMessageBytes,
                                                SerializeAgentCommand(AgentCommandMessage{AgentCommandType::Quit})))
        << (delayedRead ? "Quit delayed write succeeded" : "Quit unresponsive write succeeded");
    if (delayedRead) {
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
        std::string rawReply;
        bool disc = false;
        AgentCommandReply reply;
        EXPECT_TRUE(ReadPipeMessageOverlappedTimed(cli.get(), ov, stop.get(), 3000, 32 * 1024, kMaxAgentMessageBytes, rawReply, disc) && !disc &&
                    ValidateAndParseAgentCommandReply(rawReply, reply) && reply.ok)
            << "delayed Quit reader still receives ok reply after 80 ms";
    }
    // Keep client handle open across WaitUntil in the unresponsive-reader subcase to verify bounded drain does not hang.
    const bool exited = WaitUntil([&] { return exitCode.load() != -1; }, 1500);
    EXPECT_TRUE(exited) << (delayedRead ? "delayed Quit host exited within 1500 ms" : "unresponsive Quit reader host exited within 1500 ms");
    hostGuard.StopAndJoin();
    EXPECT_EQ(exitCode.load(), 0) << (delayedRead ? "delayed Quit host exited with 0" : "unresponsive Quit reader host exited with 0");
}

TEST(DesktopAgentPipeTest, SyncErrorMoreDataAndBounds)
{
    const std::wstring pipeName = UniquePipe(L"MoreData", 1);
    const std::string payload52k = MakeAsciiPayload(52 * 1024, 'A');
    const std::string payload400k = MakeAsciiPayload(400 * 1024, 'B');
    const std::string payload1400k = MakeAsciiPayload(1400 * 1024, 'C');
    const winrt::handle quit{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const winrt::handle writtenEvt{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const winrt::handle readyEvt{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const winrt::handle boundReady{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    ASSERT_TRUE(quit && writtenEvt && readyEvt && boundReady) << "create MoreData pipe events";
    bool server52kOk = false;
    bool serverEchoOk = true;
    bool overLimitRejected = false;
    std::string read52k;
    DWORD err52k = 0;
    DWORD overLimitErr = 0;

    {
        StopThreadGuard serverGuard;
        serverGuard.stopEvent = quit.get();
        serverGuard.th = StartSinglePipeServer(pipeName, quit.get(), readyEvt.get(), [&](HANDLE srv, OVERLAPPED& ov) {
            if (WaitForSingleObject(writtenEvt.get(), 4000) != WAIT_OBJECT_0)
                return;
            bool disc = false;
            server52kOk = ReadPipeMessageOverlappedTimed(srv, ov, quit.get(), 4000, 32 * 1024, 1024 * 1024, read52k, disc, &err52k) && !disc;
            for (int i = 0; i < 2; ++i) {
                std::string req;
                if (!ReadPipeMessageOverlappedTimed(srv, ov, quit.get(), 5000, 32 * 1024, 2 * 1024 * 1024, req, disc) ||
                    !WritePipeMessageOverlappedTimed(srv, ov, quit.get(), 5000, 2 * 1024 * 1024, req)) {
                    serverEchoOk = false;
                    break;
                }
            }
            DrainPipeClientOverlapped(srv, ov, quit.get(), 2000);
        });
        ASSERT_EQ(WaitForSingleObject(readyEvt.get(), 3000), WAIT_OBJECT_0) << "MoreData pipe server created";
        {
            const winrt::handle cli{ConnectSameUserPipeClient(pipeName, 3000, quit.get())};
            const winrt::handle cliEv{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
            EXPECT_TRUE(cli.get() != INVALID_HANDLE_VALUE && cliEv) << "MoreData pipe client connected";
            if (cli.get() != INVALID_HANDLE_VALUE && cliEv) {
                OVERLAPPED ov{};
                ov.hEvent = cliEv.get();
                EXPECT_TRUE(WritePipeMessageOverlappedTimed(cli.get(), ov, quit.get(), 3000, 1024 * 1024, payload52k)) << "client wrote 52 KB message";
                SetEvent(writtenEvt.get());
                std::string reply400k;
                std::string reply1400k;
                bool writeOk = false;
                DWORD reqErr = 0;
                EXPECT_TRUE(SendPipeRequestOverlapped(cli.get(), payload400k, reply400k, 5000, quit.get(), &writeOk, &reqErr) && writeOk &&
                            reply400k == payload400k)
                    << "400 KB multi-chunk pipe round-trip matches byte-for-byte";
                EXPECT_TRUE(SendPipeRequestOverlapped(cli.get(), payload1400k, reply1400k, 5000, quit.get(), &writeOk, &reqErr) && writeOk &&
                            reply1400k == payload1400k)
                    << "1.4 MB multi-chunk pipe round-trip matches byte-for-byte";
            }
        }
        serverGuard.stopEvent = nullptr; // Join gracefully after client closes without aborting DrainPipeClientOverlapped.
        serverGuard.StopAndJoin();
    }
    EXPECT_TRUE(server52kOk && read52k == payload52k) << "synchronous ERROR_MORE_DATA 52 KB message read intact across 32 KB chunks";
    EXPECT_TRUE(serverEchoOk) << "server echoed 400 KB and 1.4 MB messages cleanly";

    constexpr size_t kBoundLimit = 48 * 1024;
    const std::wstring boundPipe = UniquePipe(L"OverLimit", 2);
    {
        StopThreadGuard boundGuard;
        boundGuard.stopEvent = quit.get();
        boundGuard.th = StartSinglePipeServer(boundPipe, quit.get(), boundReady.get(), [&](HANDLE srv, OVERLAPPED& ov) {
            std::string msg;
            bool disc = false;
            overLimitRejected = !ReadPipeMessageOverlappedTimed(srv, ov, quit.get(), 4000, 32 * 1024, kBoundLimit, msg, disc, &overLimitErr) &&
                                overLimitErr == ERROR_INSUFFICIENT_BUFFER;
        });
        ASSERT_EQ(WaitForSingleObject(boundReady.get(), 3000), WAIT_OBJECT_0) << "OverLimit pipe server created";
        const winrt::handle cli{ConnectSameUserPipeClient(boundPipe, 3000, quit.get())};
        const winrt::handle cliEv{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        ASSERT_TRUE(cli && cli.get() != INVALID_HANDLE_VALUE && cliEv) << "OverLimit pipe client connected";
        OVERLAPPED ov{};
        ov.hEvent = cliEv.get();
        ASSERT_TRUE(WritePipeMessageOverlappedTimed(cli.get(), ov, quit.get(), 3000, kBoundLimit + 1, MakeAsciiPayload(kBoundLimit + 1, 'Z')))
            << "client wrote maxBytes+1 payload";
        // The payload fits in the pipe buffer. Keep the client alive until the server has actually read it.
        boundGuard.stopEvent = nullptr;
        boundGuard.StopAndJoin();
    }
    EXPECT_TRUE(overLimitRejected) << "expected ERROR_INSUFFICIENT_BUFFER, got " << overLimitErr;
}

TEST(DesktopAgentPipeTest, LargeLifecycleAndSettingsPayloads)
{
    {
        const std::wstring lcPipe = UniquePipe(L"LifecycleLarge", 3);
        std::wstring receivedPage;
        LifecycleCallbacks cb;
        cb.onOpenSettings = [&](const std::wstring& page) { receivedPage = page; };
        LifecycleServer lcServer(nullptr, lcPipe, cb);
        ASSERT_TRUE(WaitUntil([&] { return lcServer.Ready(); })) << "LifecycleServer ready for >20 KB payload test";
        const std::string utf8Req = R"({"cmd":"open-settings","page":"about","pad":")" + std::string(22 * 1024, 'L') + R"("})";
        const winrt::handle cli{ConnectSameUserPipeClient(lcPipe, 3000)};
        ASSERT_TRUE(cli.get() != INVALID_HANDLE_VALUE && cli) << "connected to LifecycleServer for >20 KB test";
        std::string replyRaw;
        EXPECT_TRUE(SendPipeRequestOverlapped(cli.get(), utf8Req, replyRaw, 3000) && replyRaw.find("\"accepted\"") != std::string::npos &&
                    receivedPage == L"about")
            << "LifecycleServer accepts >20 KB JSON payload across 16 KB chunks";
    }

    {
        const std::wstring cfgPipe = UniquePipe(L"SettingsLarge", 4);
        TempFileGuard cfgGuard(fs::path(DataDirectory()) / (L"pipe_settings_" + std::to_wstring(GetCurrentProcessId()) + L".json"));
        SettingsServer cfgServer(nullptr, Settings{}, cfgPipe, cfgGuard.path.wstring());
        ASSERT_TRUE(WaitUntil([&] { return cfgServer.Ready(); })) << "SettingsServer ready for >72 KB payload test";
        const winrt::handle cli{ConnectSameUserPipeClient(cfgPipe, 3000)};
        ASSERT_TRUE(cli.get() != INVALID_HANDLE_VALUE && cli) << "connected to SettingsServer for >72 KB test";
        const std::string utf8Req = MakePinsSettingsRequest(L"preview", 64, 1200, 68);
        EXPECT_GT(utf8Req.size(), 72ULL * 1024ULL) << "SettingsServer test payload exceeds 72 KB";

        std::string replyRaw;
        const bool sendOk = SendPipeRequestOverlapped(cli.get(), utf8Req, replyRaw, 4000);
        const Settings cur = cfgServer.Current();
        if (!cur.pins) {
            ADD_FAILURE() << "SettingsServer parses >72 KB preview JSON across 64 KB chunks";
            return;
        }
        EXPECT_TRUE(sendOk && replyRaw.find("\"ok\"") != std::string::npos && cur.height == 68 && cur.pins->size() == 64)
            << "SettingsServer parses >72 KB preview JSON across 64 KB chunks";
    }
}

TEST(DesktopAgentPipeTest, LargeChrome256TraySnapshotEndToEnd)
{
    const std::wstring evtPipe = UniquePipe(L"Chrome256Evt", 10);
    std::atomic_int trayCallbacks{0};
    DesktopAgentCallbacks cb;
    cb.onTrayChanged = [&] { trayCallbacks.fetch_add(1); };
    DesktopAgentClient client(cb, MakeTestEvtClientOptions(evtPipe));
    ASSERT_TRUE(WaitUntil([&] { return client.EvtServerReady(); })) << "Chrome256 Evt server ready";

    const std::vector<uint8_t> pixels256 = MakePatternBytes(256ULL * 256ULL * 4ULL, 19);
    AgentEventMessage snap1;
    snap1.type = AgentEventType::TraySnapshot;
    snap1.snapshot.icons.push_back(
        AgentTrayIconDto{L"hwnd:100:1", 100, 1, 1, 4, true, L"Chrome", L"chrome.exe", 5000, 101, false, 1, false, 256, 256, pixels256});
    for (int i = 0; i < 12; ++i) {
        const std::wstring k = L"hwnd:200:" + std::to_wstring(i + 1);
        snap1.snapshot.icons.push_back(AgentTrayIconDto{k, 200, static_cast<UINT>(i + 1), 1, 4, false, L"Icon", L"app.exe", 5001 + static_cast<DWORD>(i),
                                                        200 + static_cast<uint64_t>(i), false, static_cast<uint64_t>(i + 2), false, 32, 32,
                                                        MakePatternBytes(32ULL * 32ULL * 4ULL, static_cast<uint8_t>(i + 3))});
    }
    const std::string raw1 = SerializeAgentEvent(snap1);
    EXPECT_GT(raw1.size(), 400ULL * 1024ULL) << "256x256 + 12x 32x32 TraySnapshot exceeds 400 KB";

    const winrt::handle pipe{ConnectSameUserPipeClient(evtPipe, 3000)};
    ASSERT_TRUE(pipe.get() != INVALID_HANDLE_VALUE && pipe) << "connected single pipe for 256x256 snapshot sequence";
    std::string replyRaw1;
    bool writeOk1 = false;
    DWORD err1 = 0;
    AgentEventReply reply1;
    const bool ok1 = SendPipeRequestOverlapped(pipe.get(), raw1, replyRaw1, 5000, nullptr, &writeOk1, &err1);
    EXPECT_TRUE(ok1 && writeOk1 && ValidateAndParseAgentEventReply(replyRaw1, reply1) && reply1.ok) << "256x256 TraySnapshot #1 accepted on pipe";

    const std::vector<HostIcon> iconsAfter1 = client.Icons();
    const auto it256 = std::ranges::find_if(iconsAfter1, [](const HostIcon& ic) { return ic.key == L"hwnd:100:1"; });
    EXPECT_TRUE(iconsAfter1.size() == 13 && it256 != iconsAfter1.end() && it256->image && it256->image->width == 256 && it256->image->height == 256 &&
                it256->image->Bytes() == pixels256)
        << "client.Icons() preserves exact 256x256 pixel bytes";

    AgentEventMessage snap2 = snap1;
    snap2.snapshot.yielded = true;
    snap2.snapshot.yieldReason = TrayHostYieldReason::OtherProcess;
    snap2.snapshot.icons[0].width = 0;
    snap2.snapshot.icons[0].height = 0;
    snap2.snapshot.icons[0].pixels.clear();
    const std::string raw2 = SerializeAgentEvent(snap2);

    std::string replyRaw2;
    bool writeOk2 = false;
    DWORD err2 = 0;
    AgentEventReply reply2;
    const bool ok2 = SendPipeRequestOverlapped(pipe.get(), raw2, replyRaw2, 5000, nullptr, &writeOk2, &err2);
    EXPECT_TRUE(ok2 && writeOk2 && ValidateAndParseAgentEventReply(replyRaw2, reply2) && reply2.ok)
        << "TraySnapshot #2 succeeded on exact same pipe handle without disconnect";
    const std::vector<HostIcon> iconsAfter2 = client.Icons();
    const auto it256After2 = std::ranges::find_if(iconsAfter2, [](const HostIcon& ic) { return ic.key == L"hwnd:100:1"; });
    EXPECT_TRUE(client.Yielded() && client.YieldReason() == TrayHostYieldReason::OtherProcess && it256After2 != iconsAfter2.end() && it256After2->image &&
                it256After2->image->Bytes() == pixels256)
        << "second message on same pipe updated yield state and kept cached 256x256 icon";
    client.Shutdown();
}

TEST(DesktopAgentPipeTest, PipeReuseAndErrorNoDataTorture)
{
    {
        const std::wstring evtPipe = UniquePipe(L"TortureEvt", 20);
        DesktopAgentClient client({}, MakeTestEvtClientOptions(evtPipe));
        ASSERT_TRUE(WaitUntil([&] { return client.EvtServerReady(); })) << "Torture Evt server ready";

        bool sawFileNotFound = false;
        const int opened = TortureConnectAndClose(evtPipe, 20, sawFileNotFound);
        EXPECT_TRUE(!sawFileNotFound && opened == 20) << "20 CreateFileW+CloseHandle cycles on Evt pipe had zero ERROR_FILE_NOT_FOUND windows";

        const winrt::handle cleanEvt{ConnectSameUserPipeClient(evtPipe, 3000)};
        EXPECT_TRUE(cleanEvt.get() != INVALID_HANDLE_VALUE && cleanEvt) << "clean connect to Evt pipe succeeded after torture";
        if (cleanEvt.get() != INVALID_HANDLE_VALUE && cleanEvt) {
            AgentEventMessage yieldEvt;
            yieldEvt.type = AgentEventType::TrayYield;
            yieldEvt.yielded = true;
            yieldEvt.yieldReason = TrayHostYieldReason::OtherProcess;
            std::string replyRaw;
            AgentEventReply reply;
            EXPECT_TRUE(SendPipeRequestOverlapped(cleanEvt.get(), SerializeAgentEvent(yieldEvt), replyRaw, 3000) &&
                        ValidateAndParseAgentEventReply(replyRaw, reply) && reply.ok && client.Yielded() &&
                        client.YieldReason() == TrayHostYieldReason::OtherProcess)
                << "valid TrayYield succeeded and updated yield state after Evt torture";
        }
        client.Shutdown();
    }

    {
        const std::wstring cmdPipe = UniquePipe(L"TortureCmd", 21);
        const std::wstring evtPipe = UniquePipe(L"TortureHostEvt", 21);
        const winrt::handle stop{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        const winrt::handle hostReady{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        ASSERT_TRUE(stop && hostReady) << "create Torture Cmd events";
        constexpr uint64_t kGen = 701;

        DesktopAgentHostOptions hostOpts;
        hostOpts.cmdPipeOverride = cmdPipe;
        hostOpts.evtPipeOverride = evtPipe;
        hostOpts.stopEvent = stop.get();
        hostOpts.onReadyForTest = [&](const auto&, const auto&) { SetEvent(hostReady.get()); };
        std::atomic<int> exitCode{-1};
        StopThreadGuard hostGuard;
        hostGuard.stopEvent = stop.get();
        hostGuard.th = std::thread([&] { exitCode.store(RunDesktopAgentWithOptions(GetCurrentProcessId(), kGen, GetModuleHandleW(nullptr), hostOpts)); });
        ASSERT_EQ(WaitForSingleObject(hostReady.get(), 4000), WAIT_OBJECT_0) << "Torture Cmd host ready";

        std::string warmupReply;
        AgentCommandMessage ping{AgentCommandType::Ping};
        EXPECT_TRUE(SendNamedPipeOneShot(cmdPipe, SerializeAgentCommand(ping), warmupReply, 3000)) << "initial Ping confirmed Cmd server listening";

        bool sawFileNotFound = false;
        const int opened = TortureConnectAndClose(cmdPipe, 20, sawFileNotFound);
        EXPECT_TRUE(!sawFileNotFound && opened == 20) << "20 CreateFileW+CloseHandle cycles on Host Cmd pipe had zero ERROR_FILE_NOT_FOUND windows";

        std::string pingRaw;
        AgentCommandReply pingReply;
        EXPECT_TRUE(SendNamedPipeOneShot(cmdPipe, SerializeAgentCommand(ping), pingRaw, 3000) && ValidateAndParseAgentCommandReply(pingRaw, pingReply) &&
                    pingReply.ok && pingReply.pid == GetCurrentProcessId() && pingReply.generation == kGen)
            << "Ping via SendNamedPipeOneShot succeeded immediately after Cmd pipe torture";

        hostGuard.StopAndJoin();
        EXPECT_EQ(exitCode.load(), 0) << "Torture Cmd host exited cleanly";
    }
}

TEST(DesktopAgentPipeTest, AckStateAcrossReconnectAndCoalescedToggle)
{
    {
        const std::vector<HostIcon> icons{MakeHostIcon(L"hwnd:42:1", 32, 777, 1, L"One", L"one.exe", L"")};
        TraySnapshotAckState ackState;
        bool deferred = false;
        const AgentEventMessage msg1 =
            BuildAgentTraySnapshotEvent(icons, false, TrayHostYieldReason::None, 1000, 1, 1024 * 1024, ackState, deferred, kMaxAgentMessageBytes);
        EXPECT_TRUE(!deferred && msg1.snapshot.icons.size() == 1 && msg1.snapshot.icons[0].pixels.size() == 32 * 32 * 4)
            << "epoch 1 initial snapshot encodes icon pixels";
        ackState.RecordAck(1, msg1.snapshot, true);

        const AgentEventMessage msg2 =
            BuildAgentTraySnapshotEvent(icons, false, TrayHostYieldReason::None, 2000, 1, 1024 * 1024, ackState, deferred, kMaxAgentMessageBytes);
        EXPECT_TRUE(!deferred && msg2.snapshot.icons.size() == 1 && msg2.snapshot.icons[0].pixels.empty())
            << "constant trayCacheEpoch across Evt reconnect avoids re-encoding confirmed pixels";

        const AgentEventMessage msg3 =
            BuildAgentTraySnapshotEvent(icons, false, TrayHostYieldReason::None, 3000, 2, 1024 * 1024, ackState, deferred, kMaxAgentMessageBytes);
        EXPECT_TRUE(!deferred && msg3.snapshot.icons.size() == 1 && msg3.snapshot.icons[0].pixels.size() == 32 * 32 * 4)
            << "bumped trayCacheEpoch forces full pixel resend";
    }

    {
        const std::wstring cmdPipe = UniquePipe(L"ToggleCmd", 30);
        const std::wstring evtPipe = UniquePipe(L"ToggleEvt", 30);
        const winrt::handle stop{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        const winrt::handle evtReady{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        ASSERT_TRUE(stop && evtReady) << "create Toggle events";
        std::atomic_int snapCount{0};

        StopThreadGuard mockEvtGuard;
        mockEvtGuard.stopEvent = stop.get();
        mockEvtGuard.th = StartMockEvtServer(evtPipe, stop.get(), evtReady.get(), [&](const std::string& raw) {
            AgentEventMessage evt;
            if (ValidateAndParseAgentEvent(raw, evt) && evt.type == AgentEventType::TraySnapshot)
                snapCount.fetch_add(1);
            return SerializeAgentEventReply(AgentEventReply{true});
        });
        ASSERT_EQ(WaitForSingleObject(evtReady.get(), 3000), WAIT_OBJECT_0) << "Toggle mock Evt server ready";

        DesktopAgentHostOptions opts;
        opts.cmdPipeOverride = cmdPipe;
        opts.evtPipeOverride = evtPipe;
        opts.stopEvent = stop.get();
        std::atomic<int> exitCode{-1};
        StopThreadGuard hostGuard;
        hostGuard.stopEvent = stop.get();
        hostGuard.th = std::thread([&] { exitCode.store(RunDesktopAgentWithOptions(GetCurrentProcessId(), 702, GetModuleHandleW(nullptr), opts)); });

        const winrt::handle cmdCli{ConnectSameUserPipeClient(cmdPipe, 4000, stop.get())};
        EXPECT_TRUE(cmdCli.get() != INVALID_HANDLE_VALUE && cmdCli) << "connected Cmd pipe for SetTrayHosting toggle test";
        if (cmdCli.get() != INVALID_HANDLE_VALUE && cmdCli) {
            std::string rawReply;
            AgentCommandReply reply;
            const AgentCommandMessage enableCmd{AgentCommandType::SetTrayHosting, true};
            EXPECT_TRUE(SendPipeRequestOverlapped(cmdCli.get(), SerializeAgentCommand(enableCmd), rawReply, 3000) &&
                        ValidateAndParseAgentCommandReply(rawReply, reply) && reply.ok)
                << "SetTrayHosting(true) #1 succeeded";
            EXPECT_TRUE(WaitUntil([&] { return snapCount.load() >= 1; })) << "SetTrayHosting(true) #1 pushed TraySnapshot";
            const int afterFirst = snapCount.load();
            EXPECT_TRUE(SendPipeRequestOverlapped(cmdCli.get(), SerializeAgentCommand(enableCmd), rawReply, 3000) &&
                        ValidateAndParseAgentCommandReply(rawReply, reply) && reply.ok)
                << "SetTrayHosting(true) #2 succeeded";
            EXPECT_TRUE(WaitUntil([&] { return snapCount.load() > afterFirst; })) << "SetTrayHosting(true) #2 reset ack state and pushed fresh TraySnapshot";
            SendPipeRequestOverlapped(cmdCli.get(), SerializeAgentCommand(AgentCommandMessage{AgentCommandType::Quit}), rawReply, 1500);
        }

        mockEvtGuard.StopAndJoin();
        hostGuard.StopAndJoin();
        EXPECT_EQ(exitCode.load(), 0) << "Toggle test host exited cleanly";
    }
}

TEST(DesktopAgentPipeTest, PersistentRejectBackoffNoStorm)
{
    const std::wstring cmdPipe = UniquePipe(L"BackoffCmd", 40);
    const std::wstring evtPipe = UniquePipe(L"BackoffEvt", 40);
    const winrt::handle stop{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const winrt::handle evtReady{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const winrt::handle hostReady{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    ASSERT_TRUE(stop && evtReady && hostReady) << "create Backoff events";
    std::atomic_bool acceptNow{false};
    std::atomic_int rejectCount{0};
    std::atomic_int acceptCount{0};

    StopThreadGuard mockEvtGuard;
    mockEvtGuard.stopEvent = stop.get();
    mockEvtGuard.th = StartMockEvtServer(evtPipe, stop.get(), evtReady.get(), [&](const std::string&) {
        if (!acceptNow.load()) {
            rejectCount.fetch_add(1);
            return SerializeAgentEventReply(AgentEventReply{false, false, {}, L"invalid_event"});
        }
        acceptCount.fetch_add(1);
        return SerializeAgentEventReply(AgentEventReply{true});
    });
    ASSERT_EQ(WaitForSingleObject(evtReady.get(), 3000), WAIT_OBJECT_0) << "Backoff mock Evt server ready";

    std::function<void()> pushSnap;
    DesktopAgentHostOptions opts;
    opts.cmdPipeOverride = cmdPipe;
    opts.evtPipeOverride = evtPipe;
    opts.stopEvent = stop.get();
    opts.onReadyForTest = [&](auto s, const auto&) {
        pushSnap = std::move(s);
        SetEvent(hostReady.get());
    };
    std::atomic<int> exitCode{-1};
    StopThreadGuard hostGuard;
    hostGuard.stopEvent = stop.get();
    hostGuard.th = std::thread([&] { exitCode.store(RunDesktopAgentWithOptions(GetCurrentProcessId(), 703, GetModuleHandleW(nullptr), opts)); });

    ASSERT_TRUE(WaitForSingleObject(hostReady.get(), 4000) == WAIT_OBJECT_0 && pushSnap) << "Backoff host ready";
    for (const ULONGLONG until = GetTickCount64() + 1100; pushSnap && GetTickCount64() < until;) {
        pushSnap();
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    const int observed = rejectCount.load();
    EXPECT_TRUE(observed >= 1 && observed <= 6) << "continuous 40 Hz pushSnap during invalid_event backs off (<= 6 requests in 1100 ms)";

    acceptNow.store(true);
    if (pushSnap)
        pushSnap();
    EXPECT_TRUE(WaitUntil([&] { return acceptCount.load() >= 1; }, 4000)) << "TraySnapshot recovers once Evt server accepts";

    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    acceptCount.store(0);
    if (pushSnap)
        pushSnap();
    EXPECT_TRUE(WaitUntil([&] { return acceptCount.load() >= 1; }, 600)) << "valid snapshot ACK resets backoff so next snapshot lands within 600 ms";

    mockEvtGuard.StopAndJoin();
    hostGuard.StopAndJoin();
    EXPECT_EQ(exitCode.load(), 0) << "Backoff host exited cleanly";
}

TEST(DesktopAgentPipeTest, SinglePassBuildMatchesSerialize)
{
    const std::vector<HostIcon> icons{
        MakeHostIcon(L"hwnd:1:1", 32, 10, 1, std::wstring(400, L't'), std::wstring(400, L'e'), L"Pkg.One"),
        MakeHostIcon(L"hwnd:1:2", 32, 11, 2, std::wstring(400, L'u'), std::wstring(400, L'f'), L"Pkg.Two"),
        MakeHostIcon(L"hwnd:1:3", 32, 12, 3, std::wstring(400, L'v'), std::wstring(400, L'g'), L"Pkg.Three"),
        MakeHostIcon(L"hwnd:1:4", 32, 13, 4, std::wstring(400, L'w'), std::wstring(400, L'h'), L"Pkg.Four"),
    };

    const struct Case {
        size_t pixelBudget;
        size_t maxMsgBytes;
        bool nonEmptyIcons;
        const char* label;
    } cases[] = {
        {2 * 1024 * 1024, kMaxAgentMessageBytes, true, "normal budget single-pass matches SerializeAgentEvent"},
        {2 * 1024 * 1024, 10 * 1024, true, "bitmap shedding single-pass matches SerializeAgentEvent"},
        {2 * 1024 * 1024, 1500, true, "metadata trim single-pass matches SerializeAgentEvent"},
        {2 * 1024 * 1024, 250, true, "icon pop single-pass matches SerializeAgentEvent"},
        {1024, kMaxAgentMessageBytes, false, "empty snapshot single-pass matches SerializeAgentEvent"},
    };

    for (const auto& c : cases) {
        TraySnapshotAckState ack;
        bool deferred = false;
        std::string serialized;
        const std::vector<HostIcon> emptyIcons;
        const AgentEventMessage msg = BuildAgentTraySnapshotEvent(c.nonEmptyIcons ? icons : emptyIcons, !c.nonEmptyIcons,
                                                                  c.nonEmptyIcons ? TrayHostYieldReason::None : TrayHostYieldReason::RapidLoss, 5000, 1,
                                                                  c.pixelBudget, ack, deferred, c.maxMsgBytes, &serialized);
        EXPECT_EQ(serialized, SerializeAgentEvent(msg)) << c.label;
    }
}

TEST(DesktopAgentPipeTest, RateLimitedLogGateAndIsolatedDataDir)
{
    RateLimitedLogGate gate(5000);
    uint64_t suppressed = 99;
    EXPECT_TRUE(gate.Allow(1000, suppressed) && suppressed == 0) << "RateLimitedLogGate allows t=1000 with suppressed=0";
    EXPECT_FALSE(gate.Allow(2000, suppressed)) << "RateLimitedLogGate blocks t=2000";
    EXPECT_FALSE(gate.Allow(3000, suppressed)) << "RateLimitedLogGate blocks t=3000";
    EXPECT_TRUE(gate.Allow(6000, suppressed) && suppressed == 2) << "RateLimitedLogGate allows t=6000 with suppressed=2";
    EXPECT_FALSE(gate.Allow(6500, suppressed)) << "RateLimitedLogGate blocks t=6500";
    gate.Reset();
    suppressed = 99;
    EXPECT_TRUE(gate.Allow(6500, suppressed) && suppressed == 0) << "RateLimitedLogGate allows immediately after Reset() with suppressed=0";

    const std::wstring dataDir = DataDirectory();
    CoTaskMemGuard localAppData;
    std::wstring realAtriumDir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localAppData.ptr)) && localAppData.ptr)
        realAtriumDir = std::wstring(localAppData.ptr) + L"\\Atrium";

    EXPECT_FALSE(dataDir.empty()) << "DataDirectory() is non-empty";
    EXPECT_TRUE(realAtriumDir.empty() || FoldCase(dataDir) != FoldCase(realAtriumDir)) << "DataDirectory() does not resolve to real %LOCALAPPDATA%\\Atrium";
    EXPECT_TRUE(dataDir.ends_with(L"desktop_agent_pipe")) << "DataDirectory() ends with desktop_agent_pipe";
}

TEST(DesktopAgentPipeTest, QuitReplyDelayedReadAndUnresponsiveClient)
{
    RunQuitReplyCase(true, 1);
    RunQuitReplyCase(false, 2);
}

TEST(DesktopAgentPipeTest, SettingsServerLargeCommitAndGetReply)
{
    const std::wstring cfgPipe = UniquePipe(L"SettingsCommitGet", 5);
    TempFileGuard cfgGuard(fs::path(DataDirectory()) / (L"pipe_settings_large_" + std::to_wstring(GetCurrentProcessId()) + L".json"));
    SettingsServer cfgServer(nullptr, Settings{}, cfgPipe, cfgGuard.path.wstring());
    ASSERT_TRUE(WaitUntil([&] { return cfgServer.Ready(); })) << "SettingsServer ready for large commit+get test";
    {
        const winrt::handle cli{ConnectSameUserPipeClient(cfgPipe, 3000)};
        const winrt::handle ev{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        ASSERT_TRUE(cli.get() != INVALID_HANDLE_VALUE && cli && ev) << "connected to SettingsServer for large commit+get test";
        const std::string previewReq = MakePinsSettingsRequest(L"preview", 64, 10000, 68);
        const std::string commitReq = MakePinsSettingsRequest(L"commit", 64, 10000, 68);
        EXPECT_TRUE(previewReq.size() > 550 * 1024 && previewReq.size() < 900 * 1024) << "large preview payload is between 550 KiB and 900 KiB";
        std::string previewReply;
        std::string commitReply;
        std::string getReply;
        EXPECT_TRUE(SendPipeRequestOverlapped(cli.get(), previewReq, previewReply, 5000) && previewReply.find("\"ok\"") != std::string::npos)
            << "SettingsServer accepted ~600 KiB preview";
        EXPECT_TRUE(SendPipeRequestOverlapped(cli.get(), commitReq, commitReply, 5000) && commitReply.find("\"ok\"") != std::string::npos)
            << "SettingsServer committed ~600 KiB settings";
        OVERLAPPED ov{};
        ov.hEvent = ev.get();
        bool disc = false;
        DWORD getErr = 0;
        const bool getOk = WritePipeMessageOverlappedTimed(cli.get(), ov, nullptr, 4000, kMaxAgentMessageBytes, R"({"op":"get"})", nullptr, &getErr) &&
                           ReadPipeMessageOverlappedTimed(cli.get(), ov, nullptr, 5000, 32 * 1024, 4 * 1024 * 1024, getReply, disc, &getErr) && !disc;
        json::JsonObject parsed{nullptr};
        EXPECT_TRUE(getOk && getReply.size() > 1024 * 1024 && json::JsonObject::TryParse(Utf8ToWide(getReply), parsed) && parsed.HasKey(L"saved") &&
                    parsed.HasKey(L"current"))
            << "SettingsServer get reply > 1 MiB parses cleanly with saved and current";
    }
}

TEST(DesktopAgentPipeTest, WaitPipeOverlappedCancelStopsRead)
{
    const std::wstring pipeName = UniquePipe(L"WaitCancel", 50);
    const winrt::handle srv{CreateSameUserNamedPipeServer(pipeName)};
    const winrt::handle srvEv{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const winrt::handle quit{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const winrt::handle cliEv{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    ASSERT_TRUE(srv.get() != INVALID_HANDLE_VALUE && srvEv && quit && cliEv) << "WaitCancel pipe handles created";

    OVERLAPPED connOv{};
    OVERLAPPED ov{};
    OVERLAPPED cliOv{};
    connOv.hEvent = srvEv.get();
    cliOv.hEvent = cliEv.get();
    const BOOL connNow = ConnectNamedPipe(srv.get(), &connOv);
    EXPECT_TRUE(connNow || GetLastError() == ERROR_IO_PENDING) << "WaitCancel ConnectNamedPipe started";
    const winrt::handle cli{ConnectSameUserPipeClient(pipeName, 3000)};
    DWORD bytes = 0;
    DWORD err = 0;
    DWORD readErr = 0;
    ASSERT_TRUE(cli.get() != INVALID_HANDLE_VALUE && cli &&
                (connNow || (WaitForSingleObject(srvEv.get(), 3000) == WAIT_OBJECT_0 && GetOverlappedResult(srv.get(), &connOv, &bytes, FALSE))))
        << "WaitCancel client/server connected";
    PipeDisconnectGuard guard{srv.get()};

    char buf[16]{};
    auto issuePendingRead = [&] {
        ov = {};
        ov.hEvent = srvEv.get();
        ResetEvent(srvEv.get());
        return !ReadFile(srv.get(), buf, sizeof(buf), nullptr, &ov) && GetLastError() == ERROR_IO_PENDING;
    };
    bool completed = true;
    bool disc = false;
    EXPECT_TRUE(issuePendingRead()) << "WaitCancel timeout ReadFile pending";
    EXPECT_TRUE(!WaitPipeOverlapped(srv.get(), ov, quit.get(), 40, bytes, err, &completed) && err == ERROR_TIMEOUT && !completed)
        << "WaitPipeOverlapped returns false with ERROR_TIMEOUT and completed=false on timeout";
    EXPECT_TRUE(issuePendingRead()) << "WaitCancel quit ReadFile pending";
    SetEvent(quit.get());
    completed = true;
    EXPECT_TRUE(!WaitPipeOverlapped(srv.get(), ov, quit.get(), INFINITE, bytes, err, &completed) && err == ERROR_OPERATION_ABORTED && !completed)
        << "WaitPipeOverlapped returns false with ERROR_OPERATION_ABORTED and completed=false on quit";
    EXPECT_TRUE(WritePipeMessageOverlappedTimed(cli.get(), cliOv, nullptr, 2000, 1024, "ping")) << "WaitCancel client wrote ping";
    std::string msg;
    EXPECT_TRUE(!ReadPipeMessageOverlappedTimed(srv.get(), ov, quit.get(), 1000, 32 * 1024, 64 * 1024, msg, disc, &readErr) &&
                readErr == ERROR_OPERATION_ABORTED)
        << "ReadPipeMessageOverlappedTimed aborts immediately when quitEvent is already signaled";
}

} // namespace
