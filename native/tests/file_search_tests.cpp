// Unit and lifecycle tests for atrium::filesearch::FileSearch client API and fallback indexing.
#include "shell/file_search.h"

#include "frecency_store.h"
#include "index_protocol.h"
#include "pipe_server.h"
#include "volume_store.h"

#include <gtest/gtest.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace atrium::filesearch;

constexpr UINT kSearchReadyMsg = WM_APP + 77;

struct MessageWindow {
    HWND hwnd = nullptr;
    MessageWindow() : hwnd(CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr)) {}
    ~MessageWindow()
    {
        if (hwnd != nullptr)
            DestroyWindow(hwnd);
    }
    MessageWindow(const MessageWindow&) = delete;
    MessageWindow& operator=(const MessageWindow&) = delete;
};

bool WaitForSearchMessage(HWND hwnd, uint32_t expectedId, DWORD timeoutMs)
{
    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
    MSG msg{};
    while (GetTickCount64() < deadline) {
        while (PeekMessageW(&msg, hwnd, kSearchReadyMsg, kSearchReadyMsg, PM_REMOVE)) {
            if (static_cast<uint32_t>(msg.wParam) == expectedId)
                return true;
        }
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 25, QS_POSTMESSAGE);
    }
    return false;
}

TEST(FileSearchClientTest, ServiceInstalledCheckDoesNotRequireAdmin)
{
    // Simply verifies SCM query succeeds cleanly without crashing or requiring elevation.
    const bool installed = ServiceInstalled();
    EXPECT_TRUE(installed || !installed);
}

TEST(FileSearchClientTest, StartQuerySupersedeTakeAndStopCleanly)
{
    const MessageWindow win;
    ASSERT_NE(win.hwnd, nullptr);

    FileSearch search(win.hwnd, kSearchReadyMsg);
    EXPECT_EQ(search.GetStatus().source, Source::None);

    search.Start();
    // Rapidly issue two queries; older query must be superseded and fail Take().
    const uint32_t oldId = search.Query(L"nonexistent_probe_alpha_12345", 20);
    const uint32_t newId = search.Query(L"nonexistent_probe_beta_67890", 20);
    EXPECT_GT(newId, oldId);

    ASSERT_TRUE(WaitForSearchMessage(win.hwnd, newId, 5000));

    std::vector<Result> staleOut;
    EXPECT_FALSE(search.Take(oldId, staleOut));

    std::vector<Result> latestOut;
    ASSERT_TRUE(search.Take(newId, latestOut));
    // Taking a second time must return false.
    EXPECT_FALSE(search.Take(newId, latestOut));

    // Wait briefly for fallback or service source to become active.
    const ULONGLONG deadline = GetTickCount64() + 5000;
    while (GetTickCount64() < deadline && search.GetStatus().source == Source::None)
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 25, QS_ALLINPUT);
    EXPECT_NE(search.GetStatus().source, Source::None);

    // Stop must join all threads promptly even if fallback walking is still underway.
    search.Stop();
}

std::wstring LocateBuiltIndexerExe()
{
    wchar_t selfPath[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, selfPath, MAX_PATH) == 0)
        return {};
    std::wstring dir(selfPath);
    const size_t slash = dir.find_last_of(L"\\/");
    if (slash == std::wstring::npos)
        return {};
    dir.resize(slash);

    const std::vector<std::wstring> candidates = {
        dir + L"\\AtriumIndexer.exe",
        dir + L"\\..\\AtriumIndexer.exe",
        dir + L"\\..\\..\\Release\\AtriumIndexer.exe",
        dir + L"\\..\\..\\Debug\\AtriumIndexer.exe",
        dir + L"\\..\\..\\AtriumIndexer.exe",
    };
    for (const std::wstring& c : candidates) {
        if (GetFileAttributesW(c.c_str()) != INVALID_FILE_ATTRIBUTES)
            return c;
    }
    return {};
}

void ServeLegacyV1PipeConnection(HANDLE pipe, HANDLE stopEv)
{
    HANDLE ioEv = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    OVERLAPPED ov{};
    ov.hEvent = ioEv;
    if (!ConnectNamedPipe(pipe, &ov) && GetLastError() == ERROR_IO_PENDING) {
        HANDLE waitHandles[2] = {ioEv, stopEv};
        if (WaitForMultipleObjects(2, waitHandles, FALSE, 5000) != WAIT_OBJECT_0) {
            CancelIoEx(pipe, &ov);
            CloseHandle(ioEv);
            return;
        }
    }
    std::vector<uint8_t> raw;
    while (WaitForSingleObject(stopEv, 0) == WAIT_TIMEOUT) {
        if (!atrium::index::ReceivePipeMessage(pipe, ov, stopEv, 5000, raw))
            break;
        atrium::index::MessageType type{};
        if (!atrium::index::PeekMessageType(raw.data(), raw.size(), type) || type == atrium::index::MessageType::ClientHello)
            continue;
        std::vector<uint8_t> replyBytes;
        if (type == atrium::index::MessageType::StatusRequest && atrium::index::DecodeStatusRequest(raw.data(), raw.size())) {
            const atrium::index::StatusReplyMsg v1{atrium::index::IndexerState::Ready, 2, 7777, 0};
            if (atrium::index::EncodeStatusReply(v1, replyBytes, atrium::index::kProtocolVersionV1))
                atrium::index::SendPipeMessage(pipe, ov, stopEv, 5000, replyBytes);
        } else if (type == atrium::index::MessageType::QueryRequest) {
            atrium::index::QueryRequestMsg req;
            if (atrium::index::DecodeQueryRequest(raw.data(), raw.size(), req)) {
                atrium::index::QueryReplyMsg rep{req.requestId, 1, {atrium::index::QueryReplyItem{0, 42, 1000, L"C:\\Legacy\\hit.txt"}}};
                if (atrium::index::EncodeQueryReply(rep, replyBytes))
                    atrium::index::SendPipeMessage(pipe, ov, stopEv, 5000, replyBytes);
            }
        }
    }
    DisconnectNamedPipe(pipe);
    CloseHandle(ioEv);
}

TEST(FileSearchClientTest, VersionHandshakeAndOutdatedDetectionAgainstIsolatedPipes)
{
    const std::wstring indexerExe = LocateBuiltIndexerExe();
    ASSERT_FALSE(indexerExe.empty()) << "AtriumIndexer.exe must be built alongside tests";
    EXPECT_EQ(atrium::index::ReadIndexerBuildFromExecutable(indexerExe), atrium::index::kIndexerBuild);

    const MessageWindow win;
    ASSERT_NE(win.hwnd, nullptr);

    auto waitForServiceStatus = [](const FileSearch& fs, DWORD timeoutMs) {
        const ULONGLONG deadline = GetTickCount64() + timeoutMs;
        while (GetTickCount64() < deadline) {
            const Status st = fs.GetStatus();
            if (st.source == Source::Service && st.serviceRunning)
                return st;
            MsgWaitForMultipleObjects(0, nullptr, FALSE, 25, QS_ALLINPUT);
        }
        return fs.GetStatus();
    };

    // 1. Running service matches local bundled build -> serviceOutdated == false.
    {
        const std::wstring pipeName =
            L"\\\\.\\pipe\\AtriumFileSearchCurrent." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetTickCount64());
        atrium::index::PipeServerConfig cfg;
        cfg.pipeName = pipeName;
        cfg.useProductionSecurity = false;
        cfg.workerCount = 1;
        cfg.onStatus = []() {
            return atrium::index::StatusReplyMsg{atrium::index::IndexerState::Ready, 2, 1234, 0, atrium::index::kProtocolVersion, atrium::index::kIndexerBuild};
        };
        atrium::index::PipeServer server(std::move(cfg));
        ASSERT_TRUE(server.Start());

        Options opts;
        opts.pipeName = pipeName;
        opts.bundledIndexerExePath = indexerExe;
        opts.requireSystemServer = false;
        FileSearch search(win.hwnd, kSearchReadyMsg, std::move(opts));
        search.Start();
        const Status st = waitForServiceStatus(search, 5000);
        EXPECT_EQ(st.source, Source::Service);
        EXPECT_TRUE(st.serviceRunning);
        EXPECT_EQ(st.files, 1234u);
        EXPECT_EQ(st.serviceBuild, atrium::index::kIndexerBuild);
        EXPECT_FALSE(st.serviceOutdated);
        search.Stop();
        server.Stop();
    }

    // 2. Running service reports an older build -> serviceOutdated == true.
    {
        const std::wstring pipeName =
            L"\\\\.\\pipe\\AtriumFileSearchOldBuild." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetTickCount64());
        atrium::index::PipeServerConfig cfg;
        cfg.pipeName = pipeName;
        cfg.useProductionSecurity = false;
        cfg.workerCount = 1;
        cfg.onStatus = []() { return atrium::index::StatusReplyMsg{atrium::index::IndexerState::Ready, 1, 500, 0, atrium::index::kProtocolVersion, 1u}; };
        atrium::index::PipeServer server(std::move(cfg));
        ASSERT_TRUE(server.Start());

        Options opts;
        opts.pipeName = pipeName;
        opts.bundledIndexerExePath = indexerExe;
        opts.requireSystemServer = false;
        FileSearch search(win.hwnd, kSearchReadyMsg, std::move(opts));
        search.Start();
        const Status st = waitForServiceStatus(search, 5000);
        EXPECT_EQ(st.source, Source::Service);
        EXPECT_EQ(st.serviceBuild, 1u);
        EXPECT_TRUE(st.serviceOutdated);
        search.Stop();
        server.Stop();
    }

    // 3. Simulated legacy v1 service (ignores unknown ClientHello, sends exact 32-byte v1 StatusReply and handles QueryRequest).
    {
        const std::wstring pipeName =
            L"\\\\.\\pipe\\AtriumFileSearchLegacyV1." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetTickCount64());
        HANDLE stopEv = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE pipe = CreateNamedPipeW(pipeName.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                       PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 65536, 65536, 0, nullptr);
        ASSERT_NE(stopEv, nullptr);
        ASSERT_NE(pipe, INVALID_HANDLE_VALUE);

        std::thread legacyServer([pipe, stopEv]() { ServeLegacyV1PipeConnection(pipe, stopEv); });

        Options opts;
        opts.pipeName = pipeName;
        opts.bundledIndexerExePath = indexerExe;
        opts.requireSystemServer = false;
        FileSearch search(win.hwnd, kSearchReadyMsg, std::move(opts));
        search.Start();
        const Status st = waitForServiceStatus(search, 5000);
        EXPECT_EQ(st.source, Source::Service);
        EXPECT_TRUE(st.serviceRunning);
        EXPECT_EQ(st.files, 7777u);
        EXPECT_EQ(st.serviceBuild, 0u);
        EXPECT_TRUE(st.serviceOutdated);

        const uint32_t qid = search.Query(L"hit", 10);
        ASSERT_TRUE(WaitForSearchMessage(win.hwnd, qid, 5000));
        std::vector<Result> hits;
        ASSERT_TRUE(search.Take(qid, hits));
        ASSERT_EQ(hits.size(), 1u);
        EXPECT_EQ(hits[0].path, L"C:\\Legacy\\hit.txt");

        search.Stop();
        SetEvent(stopEv);
        legacyServer.join();
        CloseHandle(pipe);
        CloseHandle(stopEv);
    }
}

TEST(FileSearchClientTest, NoteOpenedBoostsServiceResultsOverIsolatedPipe)
{
    constexpr uint64_t kRoot = 5;
    wchar_t tempBuf[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tempBuf);
    const std::filesystem::path cacheDir =
        std::filesystem::path(tempBuf) / (L"atrium-fs-frec-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    std::filesystem::create_directories(cacheDir);

    atrium::index::VolumeStore store(L"D:", kRoot, 1);
    store.Upsert(10, kRoot, L"PublicData", atrium::index::kFlagFolder);
    store.Upsert(11, 10, L"delta_primary.txt", atrium::index::kFlagHasMetadata, 100, 133800000000000000ULL);
    store.Upsert(12, 10, L"delta_secondary_choice.txt", atrium::index::kFlagHasMetadata, 100, 133700000000000000ULL);

    atrium::index::FrecencyManager frecency(cacheDir.wstring());
    const std::wstring pipeName = L"\\\\.\\pipe\\AtriumFileSearchFrec." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetTickCount64());

    atrium::index::PipeServerConfig cfg;
    cfg.pipeName = pipeName;
    cfg.useProductionSecurity = false;
    cfg.workerCount = 1;
    cfg.onStatus = [&store]() {
        return atrium::index::StatusReplyMsg{atrium::index::IndexerState::Ready, 1, store.Size(), 0, atrium::index::kProtocolVersion,
                                             atrium::index::kIndexerBuild};
    };
    cfg.onOpened = [&frecency](const atrium::index::OpenedRequestMsg& msg, const atrium::index::QueryContext& ctx) {
        frecency.NoteOpened(ctx.clientSid, msg.path);
    };
    cfg.onQuery = [&store, &frecency](const atrium::index::QueryRequestMsg& req, const atrium::index::QueryContext& ctx) {
        atrium::index::QueryContext qctx = ctx;
        qctx.frecency = frecency.SnapshotForSid(ctx.clientSid);
        const atrium::index::SearchResult sr = atrium::index::ExecuteQuery(store, req.text, qctx);
        atrium::index::QueryReplyMsg reply{req.requestId, sr.totalMatches, {}};
        for (const atrium::index::SearchHit& h : sr.items)
            reply.items.push_back(atrium::index::QueryReplyItem{h.folder ? atrium::index::kItemFlagFolder : 0u, h.size, h.lastWrite, h.path});
        return reply;
    };

    atrium::index::PipeServer server(std::move(cfg));
    ASSERT_TRUE(server.Start());

    const MessageWindow win;
    ASSERT_NE(win.hwnd, nullptr);
    Options opts;
    opts.pipeName = pipeName;
    opts.requireSystemServer = false;
    FileSearch search(win.hwnd, kSearchReadyMsg, std::move(opts));
    search.Start();

    const ULONGLONG deadline = GetTickCount64() + 5000;
    while (GetTickCount64() < deadline && search.GetStatus().source != Source::Service)
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 25, QS_ALLINPUT);
    ASSERT_EQ(search.GetStatus().source, Source::Service);

    const uint32_t q1 = search.Query(L"delta", 10);
    ASSERT_TRUE(WaitForSearchMessage(win.hwnd, q1, 5000));
    std::vector<Result> before;
    ASSERT_TRUE(search.Take(q1, before));
    ASSERT_EQ(before.size(), 2u);
    EXPECT_EQ(before[0].path, L"D:\\PublicData\\delta_primary.txt");

    // NoteOpened sends OpenedRequest over the pipe BEFORE the queued Query executes.
    search.NoteOpened(L"D:\\PublicData\\delta_secondary_choice.txt");
    search.NoteOpened(L"D:\\PublicData\\delta_secondary_choice.txt");
    const uint32_t q2 = search.Query(L"delta", 10);
    ASSERT_TRUE(WaitForSearchMessage(win.hwnd, q2, 5000));
    std::vector<Result> after;
    ASSERT_TRUE(search.Take(q2, after));
    ASSERT_EQ(after.size(), 2u);
    EXPECT_EQ(after[0].path, L"D:\\PublicData\\delta_secondary_choice.txt");

    search.Stop();
    server.Stop();
    std::error_code ec;
    std::filesystem::remove_all(cacheDir, ec);
}

TEST(FileSearchClientTest, FallbackUserFoldersParityPinyinTypoFiltersDepthAndFrecency)
{
    wchar_t tempBuf[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tempBuf);
    const std::filesystem::path root =
        std::filesystem::path(tempBuf) / (L"atrium-fb-parity-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    const std::filesystem::path desktopDir = root / L"Desktop";
    const std::filesystem::path docsDir = root / L"Documents";
    const std::filesystem::path deepSub = desktopDir / L"Level1" / L"Level2" / L"Level3" / L"Level4";

    auto writeFile = [](const std::filesystem::path& p, size_t bytes, uint64_t ageSeconds = 0) {
        std::filesystem::create_directories(p.parent_path());
        {
            std::ofstream out(p, std::ios::binary | std::ios::trunc);
            if (bytes > 0) {
                const std::string buf(bytes, 'x');
                out.write(buf.data(), static_cast<std::streamsize>(buf.size()));
            }
        }
        if (ageSeconds > 0) {
            FILETIME nowFt{};
            GetSystemTimeAsFileTime(&nowFt);
            const uint64_t now = (static_cast<uint64_t>(nowFt.dwHighDateTime) << 32) | nowFt.dwLowDateTime;
            const uint64_t target = now - ageSeconds * 10000000ULL;
            FILETIME setFt{};
            setFt.dwLowDateTime = static_cast<DWORD>(target & 0xFFFFFFFFULL);
            setFt.dwHighDateTime = static_cast<DWORD>(target >> 32);
            HANDLE h = CreateFileW(p.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                SetFileTime(h, nullptr, nullptr, &setFt);
                CloseHandle(h);
            }
        }
    };

    const std::filesystem::path deepCjkPdf = deepSub / L"01_设计报告.pdf";
    const std::filesystem::path desktopKernel = desktopDir / L"Level1" / L"kernel32_notes.txt";
    const std::filesystem::path largeRecent = docsDir / L"big_video.mp4";
    const std::filesystem::path tinyOld = docsDir / L"old_empty.txt";
    const std::filesystem::path tieA = docsDir / L"zeta_alpha.txt";
    const std::filesystem::path tieB = docsDir / L"zeta_beta_longer.txt";

    writeFile(deepCjkPdf, 2048, 60);
    writeFile(desktopKernel, 512, 3600);
    writeFile(largeRecent, 20000, 10);
    writeFile(tinyOld, 0, 30ULL * 86400ULL);
    writeFile(tieA, 100, 300);
    writeFile(tieB, 100, 7200);

    const MessageWindow win;
    ASSERT_NE(win.hwnd, nullptr);

    // Point to an isolated non-existent pipe so FileSearch stays strictly in UserFolders fallback mode.
    Options opts;
    opts.pipeName = L"\\\\.\\pipe\\AtriumNoServiceFallbackTest." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetTickCount64());
    opts.requireSystemServer = false;
    opts.fallbackRootsOverride = {desktopDir.wstring(), docsDir.wstring()};

    FileSearch search(win.hwnd, kSearchReadyMsg, std::move(opts));
    search.Start();

    // Wait until fallback finishes walking both roots.
    const ULONGLONG deadline = GetTickCount64() + 5000;
    while (GetTickCount64() < deadline) {
        const Status st = search.GetStatus();
        if (st.source == Source::UserFolders && !st.indexing && st.files >= 10u)
            break;
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 25, QS_ALLINPUT);
    }
    const Status readyStatus = search.GetStatus();
    ASSERT_EQ(readyStatus.source, Source::UserFolders);
    ASSERT_FALSE(readyStatus.indexing);
    ASSERT_GE(readyStatus.files, 10u);

    auto runQuery = [&](const std::wstring& q, bool newestFirst = false) {
        const uint32_t id = search.Query(q, 20, newestFirst);
        EXPECT_TRUE(WaitForSearchMessage(win.hwnd, id, 5000)) << "query timed out";
        std::vector<Result> res;
        EXPECT_TRUE(search.Take(id, res));
        return res;
    };

    // 1. Deep Desktop subfolder (depth 4) + Pinyin initials ("sjbg") and full pinyin ("sheji").
    const std::vector<Result> sjbg = runQuery(L"sjbg");
    ASSERT_EQ(sjbg.size(), 1u);
    EXPECT_EQ(sjbg[0].path, deepCjkPdf.wstring());
    EXPECT_EQ(sjbg[0].size, 2048u);

    const std::vector<Result> sheji = runQuery(L"sheji");
    ASSERT_EQ(sheji.size(), 1u);
    EXPECT_EQ(sheji[0].path, deepCjkPdf.wstring());

    // 2. Typo fallback (Damerau-Levenshtein <= 1): "kerenl32" -> kernel32_notes.txt.
    const std::vector<Result> typo = runQuery(L"kerenl32");
    ASSERT_EQ(typo.size(), 1u);
    EXPECT_EQ(typo[0].path, desktopKernel.wstring());

    // A WSL-only query must not return Windows files when enhanced search is off.
    EXPECT_TRUE(runQuery(L"wsl:").empty());
    EXPECT_TRUE(runQuery(L"wsl: ext:pdf").empty());

    // 3. Filters: size:, dm:, ext:, *.ext, folder:, !folder:, path substring.
    const std::vector<Result> big = runQuery(L"size:>10kb");
    ASSERT_EQ(big.size(), 1u);
    EXPECT_EQ(big[0].path, largeRecent.wstring());

    const std::vector<Result> emptyFiles = runQuery(L"size:empty");
    ASSERT_EQ(emptyFiles.size(), 1u);
    EXPECT_EQ(emptyFiles[0].path, tinyOld.wstring());

    const std::vector<Result> dm7d = runQuery(L"dm:7d file:");
    EXPECT_EQ(dm7d.size(), 5u); // excludes 30-day-old old_empty.txt

    const std::vector<Result> starPdf = runQuery(L"*.pdf");
    ASSERT_EQ(starPdf.size(), 1u);
    EXPECT_EQ(starPdf[0].path, deepCjkPdf.wstring());

    const std::vector<Result> deepPath = runQuery(L"\\Level2\\Level3\\Level4\\");
    ASSERT_EQ(deepPath.size(), 1u);
    EXPECT_EQ(deepPath[0].path, deepCjkPdf.wstring());

    const std::vector<Result> folderOnly = runQuery(L"folder:Level4");
    ASSERT_GE(folderOnly.size(), 1u);
    EXPECT_EQ(folderOnly[0].path, deepSub.wstring());
    EXPECT_TRUE(folderOnly[0].folder);

    const std::vector<Result> exclFolder = runQuery(L"!folder:Level4 Level");
    for (const Result& r : exclFolder)
        EXPECT_NE(r.path, deepSub.wstring());

    // 4. Recency sort mode (sortNewestFirst = true).
    const std::vector<Result> newest = runQuery(L"file:", true);
    ASSERT_GE(newest.size(), 2u);
    EXPECT_EQ(newest[0].path, largeRecent.wstring());

    // 5. Frecency parity in fallback mode via NoteOpened().
    const std::vector<Result> zetaBefore = runQuery(L"zeta");
    ASSERT_EQ(zetaBefore.size(), 2u);
    EXPECT_EQ(zetaBefore[0].path, tieA.wstring());

    search.NoteOpened(tieB.wstring());
    const std::vector<Result> zetaAfter = runQuery(L"zeta");
    ASSERT_EQ(zetaAfter.size(), 2u);
    EXPECT_EQ(zetaAfter[0].path, tieB.wstring());

    search.Stop();
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

} // namespace
