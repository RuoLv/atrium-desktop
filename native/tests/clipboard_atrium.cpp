#include "posted.h"
#include "shell/clipboard_codec.h"
#include "shell/clipboard_history.h"
#include "shell/clipboard_store.h"

#include <gtest/gtest.h>
#include <windows.h>
#include <wincodec.h>
#include <winrt/base.h>

#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

namespace atrium::clipboard {
namespace {

namespace fs = std::filesystem;

struct TempDir {
    fs::path path;
    explicit TempDir(const wchar_t* prefix)
    {
        static std::atomic<uint64_t> seq{0};
        wchar_t base[MAX_PATH]{};
        GetTempPathW(MAX_PATH, base);
        path = fs::path(base) /
               (std::wstring(prefix) + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()) + L"-" + std::to_wstring(++seq));
        std::error_code ec;
        fs::create_directories(path, ec);
    }
    ~TempDir()
    {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
};

winrt::com_ptr<IWICImagingFactory> MakeWic()
{
    winrt::com_ptr<IWICImagingFactory> wic;
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.put()));
    return wic;
}

std::vector<uint8_t> MakeSolidDibV5(int w, int h, uint8_t b, uint8_t g, uint8_t r, uint8_t a)
{
    const size_t pixelBytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
    std::vector<uint8_t> dib(sizeof(BITMAPV5HEADER) + pixelBytes);
    BITMAPV5HEADER hdr{};
    hdr.bV5Size = sizeof(BITMAPV5HEADER);
    hdr.bV5Width = w;
    hdr.bV5Height = h;
    hdr.bV5Planes = 1;
    hdr.bV5BitCount = 32;
    hdr.bV5Compression = BI_BITFIELDS;
    hdr.bV5SizeImage = static_cast<DWORD>(pixelBytes);
    hdr.bV5RedMask = 0x00FF0000;
    hdr.bV5GreenMask = 0x0000FF00;
    hdr.bV5BlueMask = 0x000000FF;
    hdr.bV5AlphaMask = 0xFF000000;
    hdr.bV5CSType = 0x73524742;
    hdr.bV5Intent = LCS_GM_IMAGES;
    std::memcpy(dib.data(), &hdr, sizeof(hdr));
    uint8_t* px = dib.data() + sizeof(BITMAPV5HEADER);
    for (size_t i = 0; i < pixelBytes; i += 4) {
        px[i + 0] = b;
        px[i + 1] = g;
        px[i + 2] = r;
        px[i + 3] = a;
    }
    return dib;
}

std::vector<uint8_t> MakeSolidPng(IWICImagingFactory* wic, int w, int h, uint8_t b, uint8_t g, uint8_t r, uint8_t a)
{
    const auto dib = MakeSolidDibV5(w, h, b, g, r, a);
    std::vector<uint8_t> png;
    int outW = 0, outH = 0;
    EXPECT_TRUE(EncodeDibBytesToPng(wic, dib.data(), dib.size(), png, outW, outH));
    EXPECT_EQ(outW, w);
    EXPECT_EQ(outH, h);
    return png;
}

bool WriteRawBytes(const fs::path& p, const std::string& data)
{
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    if (!out)
        return false;
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    return out.good();
}

TEST(ClipboardAtriumTest, ExclusionCheckFromFormatList)
{
    EXPECT_FALSE(ShouldExcludeClipboard({{CF_UNICODETEXT, {}, std::nullopt}, {0xC001, L"PNG", std::nullopt}}));
    EXPECT_TRUE(ShouldExcludeClipboard({{CF_UNICODETEXT, {}, std::nullopt}, {0xC002, L"ExcludeClipboardContentFromMonitorProcessing", std::nullopt}}));
    EXPECT_TRUE(ShouldExcludeClipboard({{0xC003, L"excludeclipboardcontentfrommonitorprocessing", std::nullopt}}));
    EXPECT_TRUE(ShouldExcludeClipboard({{CF_UNICODETEXT, {}, std::nullopt}, {0xC004, L"Clipboard Viewer Ignore", std::nullopt}}));
    EXPECT_TRUE(ShouldExcludeClipboard({{0xC005, L"CanIncludeInClipboardHistory", 0u}}));
    EXPECT_FALSE(ShouldExcludeClipboard({{0xC005, L"CanIncludeInClipboardHistory", 1u}}));
    EXPECT_FALSE(ShouldExcludeClipboard({{0xC005, L"CanIncludeInClipboardHistory", std::nullopt}}));
}

TEST(ClipboardAtriumTest, KindPriorityFromFormatList)
{
    EXPECT_EQ(PickClipboardKind({{CF_UNICODETEXT, {}, std::nullopt}}), ItemKind::Text);
    EXPECT_EQ(PickClipboardKind({{CF_UNICODETEXT, {}, std::nullopt}, {CF_DIB, {}, std::nullopt}}), ItemKind::Image);
    EXPECT_EQ(PickClipboardKind({{CF_UNICODETEXT, {}, std::nullopt}, {CF_DIBV5, {}, std::nullopt}}), ItemKind::Image);
    EXPECT_EQ(PickClipboardKind({{CF_UNICODETEXT, {}, std::nullopt}, {0xC001, L"png", std::nullopt}}), ItemKind::Image);
    EXPECT_EQ(PickClipboardKind({{CF_UNICODETEXT, {}, std::nullopt}, {0xC001, L"PNG", std::nullopt}, {CF_HDROP, {}, std::nullopt}}), ItemKind::Files);
    EXPECT_EQ(PickClipboardKind({{0xC099, L"HTML Format", std::nullopt}}), ItemKind::Other);
    EXPECT_EQ(PickClipboardKind({}), ItemKind::Other);
}

TEST(ClipboardAtriumTest, LimitNormalizationAndTrimming)
{
    EXPECT_EQ(NormalizeClipboardLimit(100), 100u);
    EXPECT_EQ(NormalizeClipboardLimit(200), 200u);
    EXPECT_EQ(NormalizeClipboardLimit(500), 500u);
    EXPECT_EQ(NormalizeClipboardLimit(1000), 1000u);
    EXPECT_EQ(NormalizeClipboardLimit(0), 200u);
    EXPECT_EQ(NormalizeClipboardLimit(-5), 200u);
    EXPECT_EQ(NormalizeClipboardLimit(250), 200u);

    std::vector<StoredEntry> entries{
        {.id = L"newest"},
        {.id = L"mid"},
        {.id = L"old1"},
        {.id = L"old2"},
    };
    const auto droppedNone = TrimEntriesToLimit(entries, 10);
    EXPECT_TRUE(droppedNone.empty());
    EXPECT_EQ(entries.size(), 4u);

    const auto dropped = TrimEntriesToLimit(entries, 2);
    ASSERT_EQ(entries.size(), 2u);
    EXPECT_EQ(entries[0].id, L"newest");
    EXPECT_EQ(entries[1].id, L"mid");
    ASSERT_EQ(dropped.size(), 2u);
    EXPECT_EQ(dropped[0].id, L"old1");
    EXPECT_EQ(dropped[1].id, L"old2");
}

TEST(ClipboardAtriumTest, DedupeMovesExistingToTop)
{
    std::vector<StoredEntry> entries{
        {.id = L"a", .timestampFileTime = 100, .kind = ItemKind::Text, .hash = L"hashA"},
        {.id = L"b", .timestampFileTime = 200, .kind = ItemKind::Text, .hash = L"hashB"},
        {.id = L"c", .timestampFileTime = 300, .kind = ItemKind::Text, .hash = L"hashC"},
    };

    std::wstring resolvedId;
    EXPECT_TRUE(UpsertEntry(entries, {.id = L"newC", .timestampFileTime = 999, .kind = ItemKind::Text, .hash = L"hashC"}, &resolvedId));
    EXPECT_EQ(resolvedId, L"c");
    ASSERT_EQ(entries.size(), 3u);
    EXPECT_EQ(entries[0].id, L"c");
    EXPECT_EQ(entries[0].timestampFileTime, 999);
    EXPECT_EQ(entries[1].id, L"a");
    EXPECT_EQ(entries[2].id, L"b");

    EXPECT_FALSE(UpsertEntry(entries, {.id = L"d", .timestampFileTime = 1001, .kind = ItemKind::Text, .hash = L"hashD"}, &resolvedId));
    EXPECT_EQ(resolvedId, L"d");
    ASSERT_EQ(entries.size(), 4u);
    EXPECT_EQ(entries[0].id, L"d");
}

TEST(ClipboardAtriumTest, IndexSerialiseParseRoundTripAndValidation)
{
    StoredIndex src;
    src.version = 1;
    src.entries.push_back({
        .id = L"entry-1",
        .timestampFileTime = 134123456789012345LL,
        .kind = ItemKind::Text,
        .hash = L"abcdef",
        .textPreview = L"hello\n世界",
        .dataFile = L"entry-1.txt",
        .dataBytes = 13,
    });
    src.entries.push_back({
        .id = L"entry-2",
        .timestampFileTime = 134123456789012349LL,
        .kind = ItemKind::Image,
        .hash = L"123456",
        .dataFile = L"entry-2.png",
        .dataBytes = 4096,
        .imageWidth = 800,
        .imageHeight = 600,
    });
    src.entries.push_back({
        .id = L"entry-3",
        .timestampFileTime = 134123456789012355LL,
        .kind = ItemKind::Files,
        .hash = L"fedcba",
        .files = {L"C:\\Users\\Alice\\a.txt", L"D:\\Work\\中文.pdf"},
    });

    const std::wstring serialized = SerializeIndexJson(src);
    StoredIndex dst;
    ASSERT_TRUE(ParseIndexJson(serialized, dst));
    EXPECT_EQ(dst.version, 1);
    ASSERT_EQ(dst.entries.size(), 3u);

    EXPECT_EQ(dst.entries[0].id, L"entry-1");
    EXPECT_EQ(dst.entries[0].timestampFileTime, 134123456789012345LL);
    EXPECT_EQ(dst.entries[0].kind, ItemKind::Text);
    EXPECT_EQ(dst.entries[0].hash, L"abcdef");
    EXPECT_EQ(dst.entries[0].textPreview, L"hello\n世界");
    EXPECT_EQ(dst.entries[0].dataFile, L"entry-1.txt");
    EXPECT_EQ(dst.entries[0].dataBytes, 13u);

    EXPECT_EQ(dst.entries[1].id, L"entry-2");
    EXPECT_EQ(dst.entries[1].kind, ItemKind::Image);
    EXPECT_EQ(dst.entries[1].dataFile, L"entry-2.png");
    EXPECT_EQ(dst.entries[1].dataBytes, 4096u);
    EXPECT_EQ(dst.entries[1].imageWidth, 800);
    EXPECT_EQ(dst.entries[1].imageHeight, 600);

    EXPECT_EQ(dst.entries[2].id, L"entry-3");
    EXPECT_EQ(dst.entries[2].kind, ItemKind::Files);
    EXPECT_EQ(dst.entries[2].files, src.entries[2].files);

    StoredIndex bad;
    EXPECT_FALSE(ParseIndexJson(L"", bad));
    EXPECT_FALSE(ParseIndexJson(L"{\"version\":1,\"entries\":[{\"id\":\"half", bad));
    EXPECT_FALSE(ParseIndexJson(L"{\"version\":99,\"entries\":[]}", bad));

    // Unsafe paths and duplicate IDs must be rejected on parse.
    const std::wstring unsafeJson = LR"({"version":1,"entries":[{"id":"ok","kind":"text","timestamp":"1","file":"ok.txt","bytes":"2"},)"
                                    LR"({"id":"ok","kind":"text","timestamp":"2","file":"dup.txt","bytes":"2"},)"
                                    LR"({"id":"bad1","kind":"text","timestamp":"3","file":"../escape.txt","bytes":"2"},)"
                                    LR"({"id":"bad2","kind":"image","timestamp":"4","file":"wrong.txt","bytes":"2"}]})";
    StoredIndex sanitized;
    ASSERT_TRUE(ParseIndexJson(unsafeJson, sanitized));
    ASSERT_EQ(sanitized.entries.size(), 1u);
    EXPECT_EQ(sanitized.entries[0].id, L"ok");
}

TEST(ClipboardAtriumTest, ThumbnailCacheLru)
{
    ThumbnailCache cache(2);
    IconImage imgA = IconImage::FromBgra(2, 2, std::vector<uint8_t>(16, 1));
    IconImage imgB = IconImage::FromBgra(2, 2, std::vector<uint8_t>(16, 2));
    IconImage imgC = IconImage::FromBgra(2, 2, std::vector<uint8_t>(16, 3));

    cache.Put(L"a", 352, 160, imgA);
    cache.Put(L"b", 352, 160, imgB);
    EXPECT_EQ(cache.Size(), 2u);

    // Peek must not promote 'a', while Get promotes 'a' over 'b'.
    EXPECT_TRUE(cache.Peek(L"a", 352, 160).has_value());
    EXPECT_TRUE(cache.Get(L"a", 352, 160).has_value());
    cache.Put(L"c", 352, 160, imgC);

    EXPECT_TRUE(cache.Peek(L"a", 352, 160).has_value());
    EXPECT_FALSE(cache.Peek(L"b", 352, 160).has_value());
    EXPECT_TRUE(cache.Peek(L"c", 352, 160).has_value());
    EXPECT_FALSE(cache.Get(L"a", 704, 320).has_value());

    cache.PruneToIds({L"c"});
    EXPECT_EQ(cache.Size(), 1u);
    EXPECT_TRUE(cache.Peek(L"c", 352, 160).has_value());
}

TEST(ClipboardAtriumTest, ContentHashesAndWicDibV5RoundTrip)
{
    const std::string hello = "hello";
    EXPECT_EQ(HashContentSha256(ItemKind::Text, hello.data(), hello.size()), HashContentSha256(ItemKind::Text, hello.data(), hello.size()));
    EXPECT_NE(HashContentSha256(ItemKind::Text, hello.data(), hello.size()), HashContentSha256(ItemKind::Image, hello.data(), hello.size()));
    EXPECT_NE(HashFilesSha256({L"C:\\a.txt", L"C:\\b.txt"}), HashFilesSha256({L"C:\\b.txt", L"C:\\a.txt"}));

    // Verify 40-byte BITMAPINFOHEADER with BI_BITFIELDS accounts for 12-byte mask table.
    std::vector<uint8_t> dib40(sizeof(BITMAPINFOHEADER) + 12 + 4, 0);
    BITMAPINFOHEADER bih{};
    bih.biSize = sizeof(BITMAPINFOHEADER);
    bih.biWidth = 1;
    bih.biHeight = 1;
    bih.biPlanes = 1;
    bih.biBitCount = 32;
    bih.biCompression = BI_BITFIELDS;
    std::memcpy(dib40.data(), &bih, sizeof(bih));
    std::vector<uint8_t> bmp;
    ASSERT_TRUE(BuildBmpFileFromDib(dib40.data(), dib40.size(), bmp));
    BITMAPFILEHEADER bfh{};
    std::memcpy(&bfh, bmp.data(), sizeof(bfh));
    EXPECT_EQ(bfh.bfType, 0x4D42);
    EXPECT_EQ(bfh.bfOffBits, sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER) + 12u);

    const auto wic = MakeWic();
    ASSERT_TRUE(wic != nullptr);

    // Round-trip semi-transparent 400x200 DIBV5 -> PNG -> DIBV5 -> thumbnail (320x160).
    const std::vector<uint8_t> png = MakeSolidPng(wic.get(), 400, 200, 40, 80, 120, 128);
    int pw = 0, ph = 0;
    ASSERT_TRUE(InspectPngBytes(wic.get(), png.data(), png.size(), pw, ph));
    EXPECT_EQ(pw, 400);
    EXPECT_EQ(ph, 200);

    std::vector<uint8_t> dibV5;
    ASSERT_TRUE(DecodePngToDibV5(wic.get(), png, dibV5));
    ASSERT_GE(dibV5.size(), sizeof(BITMAPV5HEADER) + 400u * 200u * 4u);
    BITMAPV5HEADER v5{};
    std::memcpy(&v5, dibV5.data(), sizeof(v5));
    EXPECT_EQ(v5.bV5Width, 400);
    EXPECT_EQ(v5.bV5Height, 200);
    EXPECT_EQ(v5.bV5AlphaMask, 0xFF000000u);

    // Re-encoding DIBV5 back to PNG preserves dimensions and alpha.
    std::vector<uint8_t> png2;
    int pw2 = 0, ph2 = 0;
    ASSERT_TRUE(EncodeDibBytesToPng(wic.get(), dibV5.data(), dibV5.size(), png2, pw2, ph2));
    EXPECT_EQ(pw2, 400);
    EXPECT_EQ(ph2, 200);

    // Top-down 24bpp CF_DIB (negative biHeight) also encodes cleanly to PNG.
    std::vector<uint8_t> dib24(sizeof(BITMAPINFOHEADER) + 4u * 2u * 3u, 0);
    BITMAPINFOHEADER bih24{};
    bih24.biSize = sizeof(BITMAPINFOHEADER);
    bih24.biWidth = 2;
    bih24.biHeight = -2;
    bih24.biPlanes = 1;
    bih24.biBitCount = 24;
    bih24.biCompression = BI_RGB;
    std::memcpy(dib24.data(), &bih24, sizeof(bih24));
    std::vector<uint8_t> png24;
    int pw24 = 0, ph24 = 0;
    ASSERT_TRUE(EncodeDibBytesToPng(wic.get(), dib24.data(), dib24.size(), png24, pw24, ph24));
    EXPECT_EQ(pw24, 2);
    EXPECT_EQ(ph24, 2);

    IconImage thumb;
    int srcW = 0, srcH = 0;
    ASSERT_TRUE(DecodeScaledImage(wic.get(), png2, 352, 160, thumb, &srcW, &srcH));
    EXPECT_EQ(srcW, 400);
    EXPECT_EQ(srcH, 200);
    EXPECT_EQ(thumb.width, 320);
    EXPECT_EQ(thumb.height, 160);
    ASSERT_GE(thumb.ByteSize(), 4u);
    // Straight BGRA (40, 80, 120, 128) -> premultiplied BGRA (~20, ~40, ~60, 128).
    EXPECT_EQ(thumb.Data()[3], 128u);
}

TEST(ClipboardAtriumTest, DiskStorePersistenceDedupeTrimRemoveClearAndRecovery)
{
    const TempDir temp(L"atrium-clip-store-");
    const auto wic = MakeWic();
    ASSERT_TRUE(wic != nullptr);

    ClipboardDiskStore store(temp.path.wstring());
    ASSERT_TRUE(store.Load(3));
    EXPECT_EQ(store.TotalBytes(), 0u);

    std::wstring id1, id2, id3, id4;
    bool deduped = false;
    std::vector<std::wstring> trimmed;

    ASSERT_TRUE(store.AddText(L"  first line\r\nsecond line  ", 100, 3, id1, deduped, trimmed));
    EXPECT_FALSE(deduped);
    EXPECT_TRUE(trimmed.empty());
    EXPECT_TRUE(fs::exists(temp.path / (id1 + L".txt")));
    EXPECT_TRUE(fs::exists(temp.path / L"index.json"));

    const auto png = MakeSolidPng(wic.get(), 80, 40, 10, 20, 30, 255);
    ASSERT_TRUE(store.AddPng(png, 80, 40, 200, 3, id2, deduped, trimmed));
    EXPECT_FALSE(deduped);
    EXPECT_TRUE(fs::exists(temp.path / (id2 + L".png")));

    ASSERT_TRUE(store.AddFiles({L"C:\\alpha.txt", L"C:\\beta.txt"}, 300, 3, id3, deduped, trimmed));
    EXPECT_FALSE(deduped);
    EXPECT_EQ(store.Entries().size(), 3u);

    // TotalBytes equals index.json + entry files on disk.
    uint64_t expectedDiskBytes =
        fs::file_size(temp.path / L"index.json") + fs::file_size(temp.path / (id1 + L".txt")) + fs::file_size(temp.path / (id2 + L".png"));
    EXPECT_EQ(store.TotalBytes(), expectedDiskBytes);

    // Copying identical text again moves id1 to top without adding a second file.
    std::wstring dupId;
    ASSERT_TRUE(store.AddText(L"  first line\r\nsecond line  ", 400, 3, dupId, deduped, trimmed));
    EXPECT_TRUE(deduped);
    EXPECT_EQ(dupId, id1);
    EXPECT_EQ(store.Entries()[0].id, id1);
    EXPECT_EQ(store.Entries()[1].id, id3);
    EXPECT_EQ(store.Entries()[2].id, id2);

    // Adding a 4th item beyond limit=3 drops oldest (id2) and deletes id2.png.
    ASSERT_TRUE(store.AddText(L"fourth item", 500, 3, id4, deduped, trimmed));
    EXPECT_FALSE(deduped);
    ASSERT_EQ(trimmed.size(), 1u);
    EXPECT_EQ(trimmed[0], id2);
    EXPECT_FALSE(fs::exists(temp.path / (id2 + L".png")));

    // Leftover .tmp and orphaned .txt files are cleaned up on reload while valid index remains intact.
    ASSERT_TRUE(WriteRawBytes(temp.path / L"index.json.1.tmp", "{\"partial\":"));
    ASSERT_TRUE(WriteRawBytes(temp.path / L"orphan.txt", "stale"));

    ClipboardDiskStore reloaded(temp.path.wstring());
    ASSERT_TRUE(reloaded.Load(3));
    EXPECT_FALSE(fs::exists(temp.path / L"index.json.1.tmp"));
    EXPECT_FALSE(fs::exists(temp.path / L"orphan.txt"));
    ASSERT_EQ(reloaded.Entries().size(), 3u);
    std::wstring fullText;
    ASSERT_TRUE(reloaded.ReadEntryText(id1, fullText));
    EXPECT_EQ(fullText, L"  first line\r\nsecond line  ");

    // Shrinking limit trims and deletes removed content files.
    std::vector<std::wstring> shrinkTrimmed;
    ASSERT_TRUE(reloaded.SetLimit(1, shrinkTrimmed));
    ASSERT_EQ(reloaded.Entries().size(), 1u);
    EXPECT_EQ(reloaded.Entries()[0].id, id4);
    EXPECT_FALSE(fs::exists(temp.path / (id1 + L".txt")));

    // Remove deletes remaining item and clears index.json.
    ASSERT_TRUE(reloaded.Remove(id4));
    EXPECT_FALSE(fs::exists(temp.path / (id4 + L".txt")));
    EXPECT_FALSE(fs::exists(temp.path / L"index.json"));
    EXPECT_EQ(reloaded.TotalBytes(), 0u);

    // Half-written/corrupt index.json recovers cleanly to empty.
    ASSERT_TRUE(WriteRawBytes(temp.path / L"leftover.png", "bad"));
    ASSERT_TRUE(WriteRawBytes(temp.path / L"index.json", "{\"version\":1,\"entries\":[{"));
    EXPECT_FALSE(reloaded.Load(200));
    EXPECT_TRUE(reloaded.Entries().empty());
    EXPECT_EQ(reloaded.TotalBytes(), 0u);
    EXPECT_FALSE(fs::exists(temp.path / L"leftover.png"));
    EXPECT_FALSE(fs::exists(temp.path / L"index.json"));
}

struct TestSinkState {
    static constexpr UINT kReadyMsg = WM_APP + 10;
    static constexpr UINT kPasteMsg = WM_APP + 11;
    std::vector<Snapshot> snapshots;
    std::vector<int> pasteResults;
};

LRESULT CALLBACK TestSinkProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    auto* state = reinterpret_cast<TestSinkState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    if (state && msg == TestSinkState::kReadyMsg) {
        if (auto snap = TakePosted<Snapshot>(lParam))
            state->snapshots.push_back(std::move(*snap));
        return 0;
    }
    if (state && msg == TestSinkState::kPasteMsg) {
        state->pasteResults.push_back(static_cast<int>(wParam));
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool PumpUntil(HWND hwnd, const std::function<bool()>& done, ULONGLONG timeoutMs = 3000)
{
    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
    while (!done()) {
        MSG msg{};
        while (PeekMessageW(&msg, hwnd, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (done())
            return true;
        if (GetTickCount64() >= deadline)
            return false;
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 20, QS_ALLINPUT);
    }
    return true;
}

TEST(ClipboardAtriumTest, WorkerLazyThumbnailsAndControls)
{
    const TempDir temp(L"atrium-clip-worker-");
    const auto wic = MakeWic();
    ASSERT_TRUE(wic != nullptr);

    std::wstring imgId, txtId, filesId;
    {
        ClipboardDiskStore seed(temp.path.wstring());
        ASSERT_TRUE(seed.Load(200));
        bool deduped = false;
        std::vector<std::wstring> trimmed;
        ASSERT_TRUE(seed.AddText(L"seed text", 100, 200, txtId, deduped, trimmed));
        ASSERT_TRUE(seed.AddPng(MakeSolidPng(wic.get(), 600, 300, 20, 40, 60, 255), 600, 300, 200, 200, imgId, deduped, trimmed));
        ASSERT_TRUE(seed.AddFiles({L"C:\\seed.txt"}, 300, 200, filesId, deduped, trimmed));
    }

    TestSinkState sink;
    const HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = TestSinkProc;
    wc.hInstance = inst;
    wc.lpszClassName = L"AtriumClipboardTestSink";
    RegisterClassExW(&wc);
    HWND sinkHwnd = CreateWindowExW(0, L"AtriumClipboardTestSink", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, inst, &sink);
    ASSERT_NE(sinkHwnd, nullptr);

    {
        AtriumClipboard clip(sinkHwnd, TestSinkState::kReadyMsg, TestSinkState::kPasteMsg, 200, false, temp.path.wstring());
        clip.RequestRefresh(1.0f);
        ASSERT_TRUE(PumpUntil(sinkHwnd, [&] { return !sink.snapshots.empty(); }));

        const Snapshot& s0 = sink.snapshots.back();
        EXPECT_EQ(s0.status, Status::Ok);
        EXPECT_FALSE(s0.approximate);
        EXPECT_FALSE(s0.paused);
        EXPECT_GT(s0.bytes, 0u);
        ASSERT_EQ(s0.items.size(), 3u);
        EXPECT_EQ(s0.items[0].id, filesId);
        EXPECT_EQ(s0.items[1].id, imgId);
        EXPECT_TRUE(s0.items[1].image.Empty()); // lazy: not decoded until UI asks
        EXPECT_EQ(s0.items[2].id, txtId);

        const size_t beforeThumb = sink.snapshots.size();
        clip.RequestThumbnails({imgId}, 1.0f);
        ASSERT_TRUE(PumpUntil(sinkHwnd, [&] { return sink.snapshots.size() > beforeThumb; }));

        const Snapshot& s1 = sink.snapshots.back();
        EXPECT_FALSE(s1.items[1].image.Empty());
        EXPECT_EQ(s1.items[1].image.width, 320);
        EXPECT_EQ(s1.items[1].image.height, 160);

        const size_t beforePause = sink.snapshots.size();
        clip.SetPaused(true);
        ASSERT_TRUE(PumpUntil(sinkHwnd, [&] { return sink.snapshots.size() > beforePause; }));
        EXPECT_TRUE(sink.snapshots.back().paused);

        const size_t beforeRemove = sink.snapshots.size();
        clip.Remove(imgId);
        ASSERT_TRUE(PumpUntil(sinkHwnd, [&] { return sink.snapshots.size() > beforeRemove; }));
        EXPECT_EQ(sink.snapshots.back().items.size(), 2u);
        EXPECT_FALSE(fs::exists(temp.path / (imgId + L".png")));

        const size_t beforeClear = sink.snapshots.size();
        clip.Clear();
        ASSERT_TRUE(PumpUntil(sinkHwnd, [&] { return sink.snapshots.size() > beforeClear; }));
        EXPECT_TRUE(sink.snapshots.back().items.empty());
        EXPECT_EQ(sink.snapshots.back().bytes, 0u);
    }

    DestroyWindow(sinkHwnd);
}

} // namespace
} // namespace atrium::clipboard
