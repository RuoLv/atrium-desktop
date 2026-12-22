// Icon packs: pack.json and loose folders, matching, limits, decoding and its cache.

#include "shell/icon_pack.h"
#include "host_messages.h"
#include "shell/icon_pack_loader.h"
#include "shell/shell_icon.h"
#include "shell/task_model.h"

#include <roapi.h>
#include <wincodec.h>
#include <winrt/base.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace atrium;
namespace fs = std::filesystem;

namespace {

int g_failures = 0;

void Require(bool condition, const char* message)
{
    if (!condition) {
        ++g_failures;
        std::cerr << "FAIL: " << message << '\n';
    }
}

struct TempDir {
    fs::path path;

    TempDir()
    {
        wchar_t base[MAX_PATH]{};
        GetTempPathW(ARRAYSIZE(base), base);
        path = fs::path(base) / (L"atrium-icon-pack-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
        std::error_code ec;
        fs::create_directories(path, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    ~TempDir()
    {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void WriteText(const fs::path& path, const std::string& text)
{
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(text.data(), std::streamsize(text.size()));
}

void WriteBytes(const fs::path& path, const std::vector<uint8_t>& bytes)
{
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
}

std::vector<uint8_t> SolidBgra(uint32_t w, uint32_t h, uint8_t b, uint8_t g, uint8_t r, uint8_t a = 255)
{
    std::vector<uint8_t> pixels(size_t(w) * size_t(h) * 4);
    for (size_t i = 0; i < pixels.size(); i += 4) {
        pixels[i] = b;
        pixels[i + 1] = g;
        pixels[i + 2] = r;
        pixels[i + 3] = a;
    }
    return pixels;
}

std::vector<uint8_t> EncodePng(IWICImagingFactory* wic, uint32_t w, uint32_t h, const std::vector<uint8_t>& bgra)
{
    winrt::com_ptr<IStream> stream;
    winrt::com_ptr<IWICBitmap> bitmap;
    winrt::com_ptr<IWICBitmapEncoder> encoder;
    winrt::com_ptr<IWICBitmapFrameEncode> frame;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, stream.put())) ||
        FAILED(wic->CreateBitmapFromMemory(w, h, GUID_WICPixelFormat32bppPBGRA, w * 4, static_cast<UINT>(bgra.size()), const_cast<BYTE*>(bgra.data()),
                                           bitmap.put())) ||
        FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, encoder.put())) || FAILED(encoder->Initialize(stream.get(), WICBitmapEncoderNoCache)) ||
        FAILED(encoder->CreateNewFrame(frame.put(), nullptr)) || FAILED(frame->Initialize(nullptr)) || FAILED(frame->SetSize(w, h)))
        return {};
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppPBGRA;
    if (FAILED(frame->SetPixelFormat(&format)) || FAILED(frame->WriteSource(bitmap.get(), nullptr)) || FAILED(frame->Commit()) || FAILED(encoder->Commit()))
        return {};
    STATSTG stat{};
    LARGE_INTEGER zero{};
    if (FAILED(stream->Stat(&stat, STATFLAG_NONAME)) || FAILED(stream->Seek(zero, STREAM_SEEK_SET, nullptr)))
        return {};
    std::vector<uint8_t> bytes(static_cast<size_t>(stat.cbSize.QuadPart));
    ULONG read = 0;
    return SUCCEEDED(stream->Read(bytes.data(), static_cast<ULONG>(bytes.size()), &read)) && read == bytes.size() ? bytes : std::vector<uint8_t>{};
}

void CheckHelpers()
{
    Require(FoldIconPackName(L"  Google  Chrome ") == L"googlechrome", "names fold case and spaces away");
    Require(FoldIconPackName(L"微信") == L"微信", "a name without case still folds");
    Require(FoldIconPackPath(L"C:/Program Files/X/Y.PNG") == L"c:\\program files\\x\\y.png", "paths fold case and separators");

    Require(IsSafeIconPackRelativePath(L"chrome.png") && IsSafeIconPackRelativePath(L"icons/chrome.png") && IsSafeIconPackRelativePath(L"dock\\start.png"),
            "plain pack-relative paths are safe");
    Require(!IsSafeIconPackRelativePath(L"") && !IsSafeIconPackRelativePath(L"../chrome.png") && !IsSafeIconPackRelativePath(L"icons/../chrome.png") &&
                !IsSafeIconPackRelativePath(L"/chrome.png") && !IsSafeIconPackRelativePath(L"C:\\chrome.png") &&
                !IsSafeIconPackRelativePath(L"\\\\server\\share\\chrome.png") && !IsSafeIconPackRelativePath(L"icons//chrome.png") &&
                !IsSafeIconPackRelativePath(L"./chrome.png"),
            "rooted, UNC, drive and parent paths are rejected");

    Require(IsIconPackImagePath(L"a.PNG") && IsIconPackImagePath(L"a.ico") && IsIconPackImagePath(L"a.jpeg") && IsIconPackImagePath(L"a.webp") &&
                !IsIconPackImagePath(L"a.svg") && !IsIconPackImagePath(L"a.exe") && !IsIconPackImagePath(L"a") && !IsIconPackImagePath(L"a."),
            "only picture extensions are pack icons");

    IconPackSlot slot = IconPackSlot::Start;
    Require(ParseIconPackSlot(L"Launchpad", slot) && slot == IconPackSlot::Launchpad, "slot names parse case-insensitively");
    Require(ParseIconPackSlot(L"NOTIFICATIONS", slot) && slot == IconPackSlot::Notifications, "notifications is a slot");
    Require(ParseIconPackSlot(L"Spotlight", slot) && slot == IconPackSlot::Spotlight, "spotlight is a slot");
    Require(!ParseIconPackSlot(L"nowPlaying", slot) && !ParseIconPackSlot(L"desktop", slot) && !ParseIconPackSlot(L"", slot), "unknown slots are rejected");
    Require(std::wstring(IconPackSlotName(IconPackSlot::Stacks)) == L"stacks", "a slot keeps its pack name");
    Require(std::wstring(IconPackSlotName(IconPackSlot::Spotlight)) == L"spotlight", "the Spotlight slot keeps its pack name");
    Require(IconPackRoot(L"C:\\Data") == L"C:\\Data\\Icons", "packs live in Icons under the data directory");
}

void CheckLoosePack(IWICImagingFactory* wic)
{
    TempDir temp;
    WriteBytes(temp.path / L"Chrome.png", EncodePng(wic, 16, 16, SolidBgra(16, 16, 255, 0, 0)));
    WriteBytes(temp.path / L"WeChat.PNG", EncodePng(wic, 16, 16, SolidBgra(16, 16, 0, 200, 0)));
    WriteBytes(temp.path / L"sub" / L"PhotoShop.png", EncodePng(wic, 16, 16, SolidBgra(16, 16, 0, 0, 255)));
    WriteBytes(temp.path / L"dock" / L"start.png", EncodePng(wic, 16, 16, SolidBgra(16, 16, 255, 255, 0)));
    WriteBytes(temp.path / L"dock" / L"spotlight.png", EncodePng(wic, 16, 16, SolidBgra(16, 16, 200, 200, 200)));
    WriteBytes(temp.path / L"dock" / L"tray.png", EncodePng(wic, 16, 16, SolidBgra(16, 16, 0, 255, 255)));
    WriteText(temp.path / L"notes.txt", "not a picture");

    std::wstring error;
    const auto pack = IconPack::LoadDirectory(temp.path.wstring(), &error);
    Require(pack != nullptr && error.empty(), "a loose folder loads as a pack");
    if (!pack)
        return;
    Require(pack->IconCount() == 3, "the app pictures are counted, Dock entries are not");
    Require(!pack->Name().empty() && pack->Revision() > 0, "a pack has a name and a revision");

    Require(pack->FileFor({L"", L"C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe", L"", L""}) == (temp.path / L"Chrome.png").wstring(),
            "an executable matches a picture named after it");
    Require(pack->FileFor({L"", L"", L"", L"We Chat"}) == (temp.path / L"WeChat.PNG").wstring(), "a display name matches, folded");
    Require(pack->FileFor({L"", L"", L"C:\\Pins\\WeChat.lnk", L""}) == (temp.path / L"WeChat.PNG").wstring(), "a shortcut matches by its name");
    Require(pack->FileFor({L"", L"", L"", L"unknown"}).empty(), "an unknown app matches nothing");
    Require(pack->FileFor({L"", L"", L"", L""}).empty(), "an empty identity matches nothing");

    Require(pack->FileForSlot(IconPackSlot::Start) == (temp.path / L"dock" / L"start.png").wstring(), "dock/start.png is the start entry");
    Require(pack->FileForSlot(IconPackSlot::Spotlight) == (temp.path / L"dock" / L"spotlight.png").wstring(), "dock/spotlight.png is the Spotlight entry");
    Require(pack->FileForSlot(IconPackSlot::Tray) == (temp.path / L"dock" / L"tray.png").wstring(), "dock/tray.png is the tray entry");
    Require(pack->FileForSlot(IconPackSlot::Notifications).empty(), "an entry without a picture keeps its own mark");

    const auto again = IconPack::LoadDirectory(temp.path.wstring(), nullptr);
    Require(again && again->Revision() != pack->Revision(), "each load has its own revision");
}

void CheckManifestPack(IWICImagingFactory* wic)
{
    TempDir temp;
    WriteBytes(temp.path / L"art" / L"one.png", EncodePng(wic, 16, 16, SolidBgra(16, 16, 255, 0, 0)));
    WriteBytes(temp.path / L"art" / L"two.png", EncodePng(wic, 16, 16, SolidBgra(16, 16, 0, 255, 0)));
    WriteBytes(temp.path / L"art" / L"three.png", EncodePng(wic, 16, 16, SolidBgra(16, 16, 0, 0, 255)));
    WriteBytes(temp.path / L"chrome.png", EncodePng(wic, 16, 16, SolidBgra(16, 16, 255, 255, 255)));
    WriteBytes(temp.path / L"Slack.png", EncodePng(wic, 16, 16, SolidBgra(16, 16, 9, 9, 9)));
    WriteText(temp.path / L"pack.json", R"({
        "schema": 1,
        "name": "Test Pack",
        "icons": [
            { "file": "art/one.png", "apps": ["Chrome.AUMID", "chrome.exe", "Chrome"] },
            { "file": "art/two.png", "apps": "WeChat Work" }
        ],
        "dock": { "start": "art/three.png", "spotlight": "art/three.png", "nonsense": "art/three.png" }
    })");

    std::wstring error;
    const auto pack = IconPack::LoadDirectory(temp.path.wstring(), &error);
    Require(pack != nullptr && error.empty(), "a pack.json pack loads");
    if (!pack)
        return;
    Require(pack->Name() == L"Test Pack", "the pack keeps its manifest name");
    Require(pack->IconCount() == 4, "manifest icons plus the loose pictures are app icons; the Dock picture is not");
    Require(pack->FileFor({L"Chrome.AUMID", L"", L"", L"Chrome"}).ends_with(L"one.png"), "the explicit AUMID mapping wins over the loose name");
    Require(pack->FileFor({L"", L"", L"", L"WeChat Work"}).ends_with(L"two.png"), "a manifest name matches folded");
    Require(pack->FileFor({L"", L"C:\\Apps\\chrome.exe", L"", L"Chrome"}).ends_with(L"one.png"), "an explicit executable mapping wins");
    Require(pack->FileFor({L"", L"", L"", L"Chrome"}).ends_with(L"one.png"), "the explicit mapping keeps its name match");
    Require(pack->FileFor({L"", L"", L"", L"Slack"}).ends_with(L"Slack.png"), "a picture the manifest did not name is matched loosely");
    Require(pack->FileForSlot(IconPackSlot::Start).ends_with(L"three.png"), "the manifest names a Dock entry");
    Require(pack->FileForSlot(IconPackSlot::Spotlight).ends_with(L"three.png"), "the manifest names the Spotlight entry");
    Require(pack->FileForSlot(IconPackSlot::Tray).empty(), "an entry the manifest leaves out keeps its own mark");

    // The same display name in two places: the first picture in path order wins.
    WriteBytes(temp.path / L"a" / L"Dup.png", EncodePng(wic, 16, 16, SolidBgra(16, 16, 1, 1, 1)));
    WriteBytes(temp.path / L"b" / L"Dup.png", EncodePng(wic, 16, 16, SolidBgra(16, 16, 2, 2, 2)));
    const auto dup = IconPack::LoadDirectory(temp.path.wstring(), nullptr);
    Require(dup && dup->FileFor({L"", L"", L"", L"Dup"}).ends_with(L"a\\Dup.png"), "one token keeps the picture found first");

    TempDir hiddenRoot;
    WriteBytes(hiddenRoot.path / L".hidden" / L"a.png", EncodePng(wic, 16, 16, SolidBgra(16, 16, 0, 0, 0)));
    Require(IconPack::Load(hiddenRoot.path.wstring(), L".hidden", nullptr) == nullptr, "a pack id may not start with a dot");

    TempDir bad;
    WriteText(bad.path / L"pack.json", "{ not json");
    WriteBytes(bad.path / L"x.png", EncodePng(wic, 16, 16, SolidBgra(16, 16, 0, 0, 0)));
    Require(IconPack::LoadDirectory(bad.path.wstring(), &error) == nullptr && !error.empty(), "malformed pack.json is rejected");

    TempDir newer;
    WriteText(newer.path / L"pack.json", R"({"schema": 2, "icons": [{"file": "x.png", "apps": ["x"]}]})");
    WriteBytes(newer.path / L"x.png", EncodePng(wic, 16, 16, SolidBgra(16, 16, 0, 0, 0)));
    error.clear();
    Require(IconPack::LoadDirectory(newer.path.wstring(), &error) == nullptr && error.find(L"newer") != std::wstring::npos, "a newer pack schema is refused");

    TempDir escape;
    WriteBytes(escape.path / L"evil.png", EncodePng(wic, 16, 16, SolidBgra(16, 16, 0, 0, 0)));
    WriteText(escape.path / L"pack" / L"pack.json", R"({"icons": [{"file": "../evil.png", "apps": ["evil.exe"]}]})");
    error.clear();
    Require(IconPack::LoadDirectory((escape.path / L"pack").wstring(), &error) == nullptr, "a manifest cannot reach outside its folder");
}

void CheckLimits(IWICImagingFactory* wic)
{
    TempDir empty;
    std::wstring error;
    Require(IconPack::LoadDirectory(empty.path.wstring(), &error) == nullptr && !error.empty(), "a folder without pictures is not a pack");

    TempDir many;
    const auto png = EncodePng(wic, 4, 4, SolidBgra(4, 4, 0, 0, 0));
    for (size_t i = 0; i <= kIconPackMaxIcons; ++i)
        WriteBytes(many.path / (L"app" + std::to_wstring(i) + L".png"), png);
    error.clear();
    Require(IconPack::LoadDirectory(many.path.wstring(), &error) == nullptr && error.find(L"400") != std::wstring::npos,
            "a pack with more than 400 app icons is refused");

    Require(IconPack::Load(L"C:\\Data", L"..", nullptr) == nullptr && IconPack::Load(L"C:\\Data", L"a\\b", nullptr) == nullptr &&
                IconPack::Load(L"C:\\Data", L"", nullptr) == nullptr,
            "a pack id can never leave the Icons folder");
    Require(IconPack::LoadDirectory((empty.path / L"missing").wstring(), &error) == nullptr && !error.empty(), "a missing folder is refused");
}

void CheckImages(IWICImagingFactory* wic)
{
    TempDir temp;
    const auto blue = EncodePng(wic, 64, 64, SolidBgra(64, 64, 255, 0, 0));
    WriteBytes(temp.path / L"solid.png", blue);
    WriteBytes(temp.path / L"wide.png", EncodePng(wic, 64, 32, SolidBgra(64, 32, 0, 255, 0)));
    WriteBytes(temp.path / L"bad.png", {1, 2, 3, 4, 5});
    const auto pack = IconPack::LoadDirectory(temp.path.wstring(), nullptr);
    Require(pack != nullptr, "the picture pack loads");
    if (!pack)
        return;

    const std::wstring solid = (temp.path / L"solid.png").wstring();
    const IconImage first = pack->Image(solid, 32);
    Require(first.width == 32 && first.height == 32 && !first.Empty(), "a picture decodes to the size asked for");
    const uint8_t* centre = first.Data() + (size_t(16) * 32 + 16) * 4;
    Require(centre[3] == 255 && centre[0] >= 250, "an opaque picture keeps its colour at the centre");
    Require(first.Data()[(size_t(0) * 32 + 0) * 4 + 3] <= 8, "a full-bleed square picture gets rounded corners");
    Require(pack->Image(solid, 32).pixels == first.pixels, "the same picture at the same size is cached");

    // Replace the picture on disk: the file time must make the cache read it again.
    WriteBytes(temp.path / L"solid.png", EncodePng(wic, 48, 48, SolidBgra(48, 48, 0, 0, 255)));
    HANDLE file = CreateFileW(solid.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        FILETIME now{};
        GetSystemTimeAsFileTime(&now);
        ULARGE_INTEGER later{};
        later.LowPart = now.dwLowDateTime;
        later.HighPart = now.dwHighDateTime;
        later.QuadPart += 10'000'000; // a second later
        FILETIME stamp{};
        stamp.dwLowDateTime = later.LowPart;
        stamp.dwHighDateTime = later.HighPart;
        SetFileTime(file, nullptr, nullptr, &stamp);
        CloseHandle(file);
    }
    const IconImage replaced = pack->Image(solid, 32);
    const bool replacedOk =
        !replaced.Empty() && replaced.width == 32 && replaced.Data()[(size_t(16) * 32 + 16) * 4 + 2] >= 250 && replaced.Data()[(size_t(16) * 32 + 16) * 4] <= 5;
    Require(replacedOk, "a replaced picture is read again");

    const IconImage wide = pack->Image((temp.path / L"wide.png").wstring(), 32);
    Require(wide.width == 32 && wide.height == 32, "a wide picture is fitted into a square");
    Require(wide.Data()[(size_t(0) * 32 + 16) * 4 + 3] == 0 && wide.Data()[(size_t(16) * 32 + 16) * 4 + 3] == 255,
            "a wide picture is centred without cropping, transparent above");

    Require(pack->Image((temp.path / L"bad.png").wstring(), 32).Empty(), "a corrupt picture decodes to nothing");
    Require(pack->Image((temp.path / L"missing.png").wstring(), 32).Empty(), "a missing picture decodes to nothing");
    Require(pack->Image(solid, 0).width == 8, "a tiny size is clamped");
}

void CheckDockEntryWorker(IWICImagingFactory* wic)
{
    TempDir temp;
    const auto blue = EncodePng(wic, 64, 64, SolidBgra(64, 64, 255, 0, 0));
    WriteBytes(temp.path / L"dock" / L"start.png", blue);
    const auto pack = IconPack::LoadDirectory(temp.path.wstring(), nullptr);
    Require(pack != nullptr, "the Dock entry pack loads");
    if (!pack)
        return;

    detail::TaskIconWorker worker(nullptr, 0);
    worker.SetIconPack(pack);
    Require(worker.GetOrRequestSlot(L"#start", 32, IconPackSlot::Start).Empty(), "the Dock entry is empty before the worker decodes it");
    worker.SyncLiveKeys({});

    std::vector<std::wstring> done;
    std::vector<std::pair<std::wstring, std::wstring>> names;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    bool ready = false;
    while (std::chrono::steady_clock::now() < deadline) {
        worker.TakeReady(done, names);
        if (std::ranges::find(done, L"#start") != done.end()) {
            ready = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    Require(ready, "the worker reports the decoded Dock entry");
    const IconImage icon = worker.GetOrRequestSlot(L"#start", 32, IconPackSlot::Start);
    Require(icon.width == 32 && !icon.Empty(), "the Dock entry comes from the worker's cache");

    TempDir next;
    WriteBytes(next.path / L"chrome.png", blue);
    const auto replacement = IconPack::LoadDirectory(next.path.wstring(), nullptr);
    Require(replacement != nullptr, "the replacement pack loads");
    if (!replacement)
        return;
    worker.SetIconPack(replacement);
    worker.GetOrRequestSlot(L"#start", 32, IconPackSlot::Start);
    done.clear();
    names.clear();
    ready = false;
    const auto nextDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < nextDeadline) {
        worker.TakeReady(done, names);
        if (std::ranges::find(done, L"#start") != done.end()) {
            ready = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    Require(ready, "the worker reports the cleared Dock entry");
    Require(worker.GetOrRequestSlot(L"#start", 32, IconPackSlot::Start).Empty(), "a pack without the Dock entry clears the old picture");
}

void CheckAsyncPackLoad(IWICImagingFactory* wic)
{
    TempDir root;
    const auto blue = EncodePng(wic, 64, 64, SolidBgra(64, 64, 255, 0, 0));
    WriteBytes(root.path / L"loader-pack" / L"chrome.png", blue);

    HWND probe = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
    Require(probe != nullptr, "a message window for the icon pack loader");
    if (!probe)
        return;
    {
        IconPackLoader loader(probe, WM_ICON_PACK_READY);
        const uint64_t sequence = loader.Request(root.path.wstring(), L"loader-pack");
        std::optional<IconPackLoader::Result> result;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline) {
            MSG message{};
            while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
            result = loader.TakeResult();
            if (result)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        Require(result.has_value() && result->sequence == sequence && result->id == L"loader-pack" && result->pack && result->error.empty(),
                "the loader reports the pack from its worker thread");
        if (result && result->pack)
            Require(result->pack->IconCount() == 1, "the loaded pack has its picture");
    }
    DestroyWindow(probe);
}

} // namespace

int main()
{
    winrt::init_apartment();
    winrt::com_ptr<IWICImagingFactory> wic;
    Require(SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.put()))) && wic, "WIC factory");
    if (!wic)
        return 1;
    CheckHelpers();
    CheckLoosePack(wic.get());
    CheckManifestPack(wic.get());
    CheckLimits(wic.get());
    CheckImages(wic.get());
    CheckDockEntryWorker(wic.get());
    CheckAsyncPackLoad(wic.get());
    wic = nullptr;
    if (g_failures) {
        std::cerr << g_failures << " icon pack check(s) failed\n";
        return 1;
    }
    std::cout << "Icon pack checks passed\n";
    return 0;
}
