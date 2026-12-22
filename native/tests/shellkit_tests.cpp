#include "localization.h"
#include "posted.h"
#include "shell/drag_out.h"
#include "shell/drop_target.h"
#include "shell/file_sizes.h"
#include "shell/recent_files.h"
#include "shell/shelf_store.h"

#include <gtest/gtest.h>
#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wincodec.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace atrium {
namespace {

namespace fs = std::filesystem;

struct TempTestDir {
    fs::path path;

    explicit TempTestDir(const wchar_t* tag)
    {
        static std::atomic<uint64_t> seq{0};
        wchar_t base[MAX_PATH]{};
        GetTempPathW(MAX_PATH, base);
        path = fs::path(base) / (std::wstring(L"atrium-shellkit-") + tag + L"-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(++seq));
        std::error_code ec;
        fs::create_directories(path, ec);
    }

    ~TempTestDir()
    {
        std::error_code ec;
        fs::remove_all(path, ec);
    }

    TempTestDir(const TempTestDir&) = delete;
    TempTestDir& operator=(const TempTestDir&) = delete;
};

void WriteSizedFile(const fs::path& p, size_t bytes)
{
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    std::string payload(bytes, 'a');
    out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
}

void SetFileWriteTimeFt(const fs::path& p, int64_t ftTicks)
{
    HANDLE file = CreateFileW(p.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return;
    const FILETIME ft{static_cast<DWORD>(static_cast<uint64_t>(ftTicks) & 0xFFFFFFFFULL), static_cast<DWORD>(static_cast<uint64_t>(ftTicks) >> 32)};
    SetFileTime(file, nullptr, nullptr, &ft);
    CloseHandle(file);
}

struct NotifyWindow {
    HWND hwnd = nullptr;
    ATOM atom = 0;
    HINSTANCE instance = GetModuleHandleW(nullptr);
    static constexpr UINT kWatchMsg = WM_APP + 71;
    static constexpr UINT kSizeMsg = WM_APP + 72;
    std::atomic<int> watchCount{0};
    std::vector<file_sizes::SizeResult> sizeResults;

    NotifyWindow()
    {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = &Proc;
        wc.hInstance = instance;
        wc.lpszClassName = L"AtriumShellkitTestNotify";
        atom = RegisterClassExW(&wc);
        hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, instance, this);
    }

    ~NotifyWindow()
    {
        if (hwnd)
            DestroyWindow(hwnd);
        if (atom)
            UnregisterClassW(reinterpret_cast<LPCWSTR>(static_cast<ULONG_PTR>(atom)), instance);
    }

    NotifyWindow(const NotifyWindow&) = delete;
    NotifyWindow& operator=(const NotifyWindow&) = delete;

    void PumpFor(DWORD ms) const
    {
        const ULONGLONG deadline = GetTickCount64() + ms;
        for (;;) {
            MSG msg{};
            while (PeekMessageW(&msg, hwnd, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline)
                break;
            MsgWaitForMultipleObjects(0, nullptr, FALSE, static_cast<DWORD>(std::min<ULONGLONG>(20, deadline - now)), QS_ALLINPUT);
        }
    }

private:
    static LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM w, LPARAM l)
    {
        if (m == WM_NCCREATE) {
            const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(l);
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return TRUE;
        }
        auto* self = reinterpret_cast<NotifyWindow*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (!self)
            return DefWindowProcW(h, m, w, l);
        if (m == kWatchMsg) {
            self->watchCount.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        if (m == kSizeMsg) {
            if (const auto res = TakePosted<file_sizes::SizeResult>(l))
                self->sizeResults.push_back(*res);
            return 0;
        }
        return DefWindowProcW(h, m, w, l);
    }
};

std::vector<uint8_t> EncodeTestPng2x2()
{
    winrt::com_ptr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.put()))) || !wic)
        return {};
    winrt::com_ptr<IStream> stream;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, stream.put())) || !stream)
        return {};
    winrt::com_ptr<IWICBitmapEncoder> encoder;
    if (FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, encoder.put())) || FAILED(encoder->Initialize(stream.get(), WICBitmapEncoderNoCache)))
        return {};
    winrt::com_ptr<IWICBitmapFrameEncode> frame;
    if (FAILED(encoder->CreateNewFrame(frame.put(), nullptr)) || FAILED(frame->Initialize(nullptr)) || FAILED(frame->SetSize(2, 2)))
        return {};
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(frame->SetPixelFormat(&fmt)))
        return {};
    // 2x2 BGRA: top row red/green, bottom row blue/white
    std::array<uint8_t, 16> pixels{
        0x00, 0x00, 0xFF, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0xFF, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    };
    if (FAILED(frame->WritePixels(2, 8, static_cast<UINT>(pixels.size()), pixels.data())) || FAILED(frame->Commit()) || FAILED(encoder->Commit()))
        return {};

    STATSTG st{};
    if (FAILED(stream->Stat(&st, STATFLAG_NONAME)) || st.cbSize.QuadPart == 0)
        return {};
    LARGE_INTEGER zero{};
    stream->Seek(zero, STREAM_SEEK_SET, nullptr);
    std::vector<uint8_t> out(static_cast<size_t>(st.cbSize.QuadPart));
    ULONG read = 0;
    if (FAILED(stream->Read(out.data(), static_cast<ULONG>(out.size()), &read)))
        return {};
    out.resize(read);
    return out;
}

template<class Fn> void RunOnStaThread(Fn&& fn)
{
    std::thread worker([fn = std::forward<Fn>(fn)]() mutable {
        const HRESULT ole = OleInitialize(nullptr);
        fn();
        if (SUCCEEDED(ole))
            OleUninitialize();
    });
    worker.join();
}

// Wraps an existing IDataObject exposing only a single clipboard format (e.g. CFSTR_SHELLIDLIST)
// so ExtractPathsFromDataObject's non-CF_HDROP fallback can be tested cleanly.
struct SingleFormatDataObject : winrt::implements<SingleFormatDataObject, IDataObject> {
    winrt::com_ptr<IDataObject> inner;
    CLIPFORMAT allowedFormat = 0;

    SingleFormatDataObject(winrt::com_ptr<IDataObject> src, CLIPFORMAT cf) : inner(std::move(src)), allowedFormat(cf) {}

    bool Allowed(const FORMATETC* fe) const { return fe && fe->cfFormat == allowedFormat; }

    HRESULT STDMETHODCALLTYPE GetData(FORMATETC* fe, STGMEDIUM* sm) noexcept override { return Allowed(fe) && inner ? inner->GetData(fe, sm) : DV_E_FORMATETC; }
    HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC*, STGMEDIUM*) noexcept override { return DATA_E_FORMATETC; }
    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* fe) noexcept override { return Allowed(fe) && inner ? inner->QueryGetData(fe) : DV_E_FORMATETC; }
    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC*, FORMATETC* out) noexcept override
    {
        if (out)
            *out = {};
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE SetData(FORMATETC*, STGMEDIUM*, BOOL) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD, IEnumFORMATETC**) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) noexcept override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) noexcept override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA**) noexcept override { return OLE_E_ADVISENOTSUPPORTED; }
};

class ShellkitTest : public ::testing::Test {
protected:
    void SetUp() override { SetLanguage(L"en"); }
};

TEST_F(ShellkitTest, FormatSizeUnitsAndApproximate)
{
    EXPECT_EQ(file_sizes::FormatSize(0, false), L"0.0 KB");
    EXPECT_EQ(file_sizes::FormatSize(0, true), L"About 0.0 KB");
    EXPECT_EQ(file_sizes::FormatSize(512, false), L"0.5 KB");
    EXPECT_EQ(file_sizes::FormatSize(1024, false), L"1.0 KB");
    EXPECT_EQ(file_sizes::FormatSize(1024ULL * 1024ULL, false), L"1.0 MB");
    EXPECT_EQ(file_sizes::FormatSize(2411724ULL, false), L"2.3 MB");
    EXPECT_EQ(file_sizes::FormatSize(2411724ULL, true), L"About 2.3 MB");
    EXPECT_EQ(file_sizes::FormatSize(1610612736ULL, false), L"1.5 GB");
    EXPECT_EQ(file_sizes::FormatSize(1610612736ULL, true), L"About 1.5 GB");
}

TEST_F(ShellkitTest, EntryBudget10000ApproximationFlag)
{
    file_sizes::EntryBudget exactBudget;
    for (size_t i = 0; i < file_sizes::kMaxEntries; ++i)
        ASSERT_TRUE(exactBudget.TryAdd(10)) << "entry " << i << " within 10,000 limit";
    EXPECT_FALSE(exactBudget.approximate);
    EXPECT_EQ(exactBudget.entries, file_sizes::kMaxEntries);
    EXPECT_EQ(exactBudget.bytes, 100'000ULL);

    EXPECT_FALSE(exactBudget.TryAdd(10)) << "10,001st entry exceeds limit and marks approximate";
    EXPECT_TRUE(exactBudget.approximate);
    EXPECT_EQ(exactBudget.entries, file_sizes::kMaxEntries);
    EXPECT_EQ(exactBudget.bytes, 100'000ULL);
}

TEST_F(ShellkitTest, FileSizesSkipsMissingAndCloudAttributesAndMeasuresRecursively)
{
    EXPECT_TRUE(file_sizes::ShouldSkipAttributes(INVALID_FILE_ATTRIBUTES));
    EXPECT_TRUE(file_sizes::ShouldSkipAttributes(FILE_ATTRIBUTE_OFFLINE));
    EXPECT_TRUE(file_sizes::ShouldSkipAttributes(FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS));
    EXPECT_TRUE(file_sizes::ShouldSkipAttributes(FILE_ATTRIBUTE_RECALL_ON_OPEN));
    EXPECT_FALSE(file_sizes::ShouldSkipAttributes(FILE_ATTRIBUTE_NORMAL | FILE_ATTRIBUTE_ARCHIVE));

    TempTestDir tmp(L"sizes");
    const fs::path f1 = tmp.path / L"a.bin";
    const fs::path sub = tmp.path / L"sub";
    const fs::path f2 = sub / L"b.bin";
    const fs::path f3 = sub / L"c.bin";
    WriteSizedFile(f1, 100);
    WriteSizedFile(f2, 250);
    WriteSizedFile(f3, 50);

    const std::vector<std::wstring> paths{f1.wstring(), sub.wstring(), (tmp.path / L"missing.bin").wstring()};
    const file_sizes::SizeEstimate exact = file_sizes::MeasurePaths(paths);
    EXPECT_EQ(exact.bytes, 400ULL);
    EXPECT_FALSE(exact.approximate);
    EXPECT_EQ(exact.entriesVisited, 4u); // f1 + sub + f2 + f3

    const file_sizes::SizeEstimate capped = file_sizes::MeasurePaths(paths, 3);
    EXPECT_TRUE(capped.approximate);
    EXPECT_EQ(capped.entriesVisited, 3u);
    EXPECT_LT(capped.bytes, 400ULL);
}

TEST_F(ShellkitTest, SizeCalculatorCancelsOlderRequestAndPostsLatest)
{
    TempTestDir tmp(L"sizecalc");
    const fs::path f1 = tmp.path / L"one.bin";
    const fs::path f2 = tmp.path / L"two.bin";
    WriteSizedFile(f1, 123);
    WriteSizedFile(f2, 456);

    NotifyWindow win;
    ASSERT_NE(win.hwnd, nullptr);
    {
        file_sizes::SizeCalculator calc(win.hwnd, NotifyWindow::kSizeMsg);
        const uint64_t req1 = calc.Request({f1.wstring()});
        const uint64_t req2 = calc.Request({f1.wstring(), f2.wstring()});
        EXPECT_GT(req2, req1);

        const ULONGLONG deadline = GetTickCount64() + 3000;
        while (GetTickCount64() < deadline) {
            win.PumpFor(20);
            const bool gotLatest = std::ranges::any_of(win.sizeResults, [req2](const file_sizes::SizeResult& r) { return r.requestId == req2; });
            if (gotLatest)
                break;
        }
        ASSERT_FALSE(win.sizeResults.empty());
        EXPECT_EQ(win.sizeResults.back().requestId, req2);
        EXPECT_EQ(win.sizeResults.back().bytes, 579ULL);
        EXPECT_FALSE(win.sizeResults.back().approximate);
    }
}

TEST_F(ShellkitTest, ShelfSerialiseParseDedupeAndMissingFlag)
{
    EXPECT_EQ(shelf::NormalizePath(L"  C:/Temp/sub/  "), L"C:\\Temp\\sub");
    EXPECT_EQ(shelf::NormalizePath(L"D:/"), L"D:\\");

    std::vector<shelf::Item> list;
    EXPECT_TRUE(shelf::AddEntry(list, L"C:/Docs/a.txt", 100));
    EXPECT_TRUE(shelf::AddEntry(list, L"C:\\Docs\\b.txt", 200));
    ASSERT_EQ(list.size(), 2u);
    EXPECT_EQ(list[0].path, L"C:\\Docs\\b.txt");
    EXPECT_EQ(list[1].path, L"C:\\Docs\\a.txt");

    // Re-adding case-insensitively dedupes and promotes to newest-first.
    EXPECT_TRUE(shelf::AddEntry(list, L"c:\\docs\\A.TXT", 300));
    ASSERT_EQ(list.size(), 2u);
    EXPECT_EQ(list[0].path, L"c:\\docs\\A.TXT");
    EXPECT_EQ(list[0].addedFileTime, 300);
    EXPECT_EQ(list[1].path, L"C:\\Docs\\b.txt");

    const std::wstring json = shelf::SerializeJson(list);
    std::vector<shelf::Item> parsed;
    ASSERT_TRUE(shelf::ParseJson(json, parsed));
    ASSERT_EQ(parsed.size(), 2u);
    EXPECT_EQ(parsed[0].path, L"c:\\docs\\A.TXT");
    EXPECT_EQ(parsed[0].addedFileTime, 300);
    EXPECT_EQ(parsed[1].path, L"C:\\Docs\\b.txt");
    EXPECT_EQ(parsed[1].addedFileTime, 200);

    std::vector<shelf::Item> invalid;
    EXPECT_FALSE(shelf::ParseJson(L"{broken", invalid));
    EXPECT_TRUE(shelf::RemoveEntry(parsed, L"C:/DOCS/B.TXT"));
    EXPECT_EQ(parsed.size(), 1u);

    // Persistence round-trip with missing file flagged rather than dropped.
    TempTestDir tmp(L"shelfstore");
    const fs::path storeFile = tmp.path / L"shelf.json";
    const fs::path existingFile = tmp.path / L"keep.txt";
    const fs::path missingFile = tmp.path / L"gone.txt";
    WriteSizedFile(existingFile, 12);
    WriteSizedFile(missingFile, 12);

    {
        shelf::Store store(storeFile.wstring());
        EXPECT_TRUE(store.Load());
        EXPECT_TRUE(store.Add(missingFile.wstring(), 1000));
        EXPECT_TRUE(store.Add(existingFile.wstring(), 2000));
        ASSERT_EQ(store.Items().size(), 2u);
        EXPECT_FALSE(store.Items()[0].missing);
        EXPECT_FALSE(store.Items()[1].missing);
    }

    std::error_code ec;
    fs::remove(missingFile, ec);
    {
        shelf::Store reloaded(storeFile.wstring());
        ASSERT_TRUE(reloaded.Load());
        ASSERT_EQ(reloaded.Items().size(), 2u) << "missing item must be kept, not dropped";
        EXPECT_EQ(reloaded.Items()[0].path, existingFile.wstring());
        EXPECT_FALSE(reloaded.Items()[0].missing);
        EXPECT_EQ(reloaded.Items()[1].path, missingFile.wstring());
        EXPECT_TRUE(reloaded.Items()[1].missing);

        EXPECT_TRUE(reloaded.Remove(existingFile.wstring()));
        EXPECT_EQ(reloaded.Items().size(), 1u);
        EXPECT_TRUE(reloaded.Clear());
        EXPECT_TRUE(reloaded.Items().empty());
    }
}

TEST_F(ShellkitTest, RecentFallbackOrderingAndPolicyMatrix)
{
    EXPECT_TRUE(recent::IsRecentEnabled({}));
    EXPECT_TRUE(recent::IsRecentEnabled({1u, std::nullopt, std::nullopt}));
    EXPECT_FALSE(recent::IsRecentEnabled({0u, std::nullopt, std::nullopt}));
    EXPECT_FALSE(recent::IsRecentEnabled({1u, 1u, std::nullopt}));
    EXPECT_FALSE(recent::IsRecentEnabled({1u, 0u, 1u}));

    std::vector<recent::Entry> candidates{
        {L"C:\\old.txt", L"", L"", 100},
        {L"C:\\new.txt", L"", L"", 300},
        {L"c:\\NEW.TXT", L"", L"", 250},
        {L"C:\\mid.txt", L"", L"", 200},
    };
    const std::vector<recent::Entry> ordered = recent::OrderAndDedupeFallbackEntries(candidates, 2);
    ASSERT_EQ(ordered.size(), 2u);
    EXPECT_EQ(ordered[0].path, L"C:\\new.txt");
    EXPECT_EQ(ordered[0].name, L"new.txt");
    EXPECT_EQ(ordered[0].folder, L"C:\\");
    EXPECT_EQ(ordered[0].modifiedFileTime, 300);
    EXPECT_EQ(ordered[1].path, L"C:\\mid.txt");

    RunOnStaThread([] {
        const recent::LoadResult zero = recent::Load(0);
        EXPECT_TRUE(zero.entries.empty());
        const recent::LoadResult loaded = recent::Load(50);
        EXPECT_LE(loaded.entries.size(), 50u);
        for (const recent::Entry& e : loaded.entries) {
            EXPECT_TRUE(recent::IsLocalDriveFilePath(e.path));
            EXPECT_FALSE(e.name.empty());
        }
        (void)recent::Enabled();
    });
}

TEST_F(ShellkitTest, RecentWatcherPostsOnDirectoryChange)
{
    TempTestDir tmp(L"recentwatch");
    NotifyWindow win;
    ASSERT_NE(win.hwnd, nullptr);

    recent::Watcher watcher(win.hwnd, NotifyWindow::kWatchMsg, tmp.path.wstring());
    win.PumpFor(80);
    const int before = win.watchCount.load(std::memory_order_relaxed);

    WriteSizedFile(tmp.path / L"sample.lnk", 8);
    const ULONGLONG deadline = GetTickCount64() + 3000;
    while (GetTickCount64() < deadline) {
        win.PumpFor(25);
        if (win.watchCount.load(std::memory_order_relaxed) > before)
            break;
    }
    EXPECT_GT(win.watchCount.load(std::memory_order_relaxed), before);
}

TEST_F(ShellkitTest, DragOutAndDropTargetHelpers)
{
    EXPECT_EQ(drop_target::AllowedDropEffect(DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK), DROPEFFECT_LINK);
    EXPECT_EQ(drop_target::AllowedDropEffect(DROPEFFECT_COPY | DROPEFFECT_MOVE), DROPEFFECT_COPY);
    EXPECT_EQ(drop_target::AllowedDropEffect(DROPEFFECT_MOVE), DROPEFFECT_NONE);
    EXPECT_EQ(drop_target::AllowedDropEffect(DROPEFFECT_NONE), DROPEFFECT_NONE);

    TempTestDir tmp(L"dragdrop");
    const fs::path dragDir = tmp.path / L"drag";
    const fs::path fileA = tmp.path / L"dir1" / L"alpha.txt";
    const fs::path fileB = tmp.path / L"dir2" / L"beta.txt";
    WriteSizedFile(fileA, 16);
    WriteSizedFile(fileB, 24);

    // Prune test: files older than 1 day are deleted, fresh files kept.
    std::error_code ec;
    fs::create_directories(dragDir, ec);
    const fs::path oldPng = dragDir / L"old.png";
    const fs::path freshPng = dragDir / L"fresh.png";
    WriteSizedFile(oldPng, 8);
    WriteSizedFile(freshPng, 8);
    FILETIME ftNow{};
    GetSystemTimeAsFileTime(&ftNow);
    const int64_t nowTicks = static_cast<int64_t>((static_cast<uint64_t>(ftNow.dwHighDateTime) << 32) | ftNow.dwLowDateTime);
    SetFileWriteTimeFt(oldPng, nowTicks - drag_out::kOneDayFileTimeTicks - 60'000'000LL);
    SetFileWriteTimeFt(freshPng, nowTicks - 60'000'000LL);

    const std::vector<uint8_t> png = EncodeTestPng2x2();
    ASSERT_FALSE(png.empty());

    RunOnStaThread([&] {
        // Text drag object
        const winrt::com_ptr<IDataObject> textObj = drag_out::CreateTextDataObject(L"hello atrium");
        ASSERT_TRUE(textObj);
        FORMATETC feText{CF_UNICODETEXT, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        EXPECT_EQ(textObj->QueryGetData(&feText), S_OK);
        STGMEDIUM smText{};
        ASSERT_EQ(textObj->GetData(&feText, &smText), S_OK);
        const auto* chars = static_cast<const wchar_t*>(GlobalLock(smText.hGlobal));
        ASSERT_NE(chars, nullptr);
        EXPECT_EQ(std::wstring(chars), L"hello atrium");
        GlobalUnlock(smText.hGlobal);
        ReleaseStgMedium(&smText);

        // Image drag object: PNG + CF_DIBV5 + temp CF_HDROP + old file pruning
        const winrt::com_ptr<IDataObject> imgObj = drag_out::CreateImageDataObject(png, dragDir.wstring());
        ASSERT_TRUE(imgObj);
        EXPECT_FALSE(fs::exists(oldPng));
        EXPECT_TRUE(fs::exists(freshPng));

        const auto cfPng = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(L"PNG"));
        FORMATETC fePng{cfPng, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        FORMATETC feDib{CF_DIBV5, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        FORMATETC feDrop{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        EXPECT_EQ(imgObj->QueryGetData(&fePng), S_OK);
        EXPECT_EQ(imgObj->QueryGetData(&feDib), S_OK);
        EXPECT_EQ(imgObj->QueryGetData(&feDrop), S_OK);

        STGMEDIUM smDib{};
        ASSERT_EQ(imgObj->GetData(&feDib, &smDib), S_OK);
        const auto* dib = static_cast<const BITMAPV5HEADER*>(GlobalLock(smDib.hGlobal));
        ASSERT_NE(dib, nullptr);
        EXPECT_EQ(dib->bV5Size, sizeof(BITMAPV5HEADER));
        EXPECT_EQ(dib->bV5Width, 2);
        EXPECT_EQ(dib->bV5Height, 2);
        EXPECT_EQ(dib->bV5BitCount, 32);
        EXPECT_EQ(dib->bV5Compression, static_cast<DWORD>(BI_BITFIELDS));
        GlobalUnlock(smDib.hGlobal);
        ReleaseStgMedium(&smDib);

        const std::vector<std::wstring> imgPaths = drop_target::ExtractPathsFromDataObject(imgObj.get());
        ASSERT_EQ(imgPaths.size(), 1u);
        EXPECT_TRUE(fs::exists(imgPaths[0]));
        EXPECT_EQ(fs::path(imgPaths[0]).parent_path(), dragDir);

        // Files drag object across two different folders -> CF_HDROP & Shell IDList Array
        const std::vector<std::wstring> srcFiles{fileA.wstring(), fileB.wstring()};
        // The Shell can expand an 8.3 TEMP path. Check the files in order, including their count.
        const auto expectSourceFiles = [&srcFiles](IDataObject* data) {
            const auto paths = drop_target::ExtractPathsFromDataObject(data);
            ASSERT_EQ(paths.size(), srcFiles.size());
            for (size_t i = 0; i < paths.size(); ++i)
                EXPECT_TRUE(fs::equivalent(paths[i], srcFiles[i])) << paths[i] << " vs " << srcFiles[i];
        };
        const winrt::com_ptr<IDataObject> filesObj = drag_out::CreateFilesDataObject(srcFiles);
        ASSERT_TRUE(filesObj);
        EXPECT_TRUE(drop_target::HasFileDropData(filesObj.get()));
        expectSourceFiles(filesObj.get());

        const auto cfIdList = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_SHELLIDLIST));
        auto idListOnly = winrt::make<SingleFormatDataObject>(filesObj, cfIdList);
        EXPECT_TRUE(drop_target::HasFileDropData(idListOnly.get()));
        expectSourceFiles(idListOnly.get());

        // DropTarget registers cleanly on an OLE-initialized STA HWND.
        NotifyWindow dropWin;
        ASSERT_NE(dropWin.hwnd, nullptr);
        drop_target::DropTarget target(dropWin.hwnd, {});
        EXPECT_TRUE(target.Registered());
    });
}

} // namespace
} // namespace atrium
