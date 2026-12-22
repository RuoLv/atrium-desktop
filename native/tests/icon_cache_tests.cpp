// Verifies IconImage shared pixel buffers, AppIconCache FIFO priority & budget eviction, and Launchpad #system expansion.
#include "icon_image.h"
#include "bar.h"
#include "shell/app_catalog.h"
#include "shell/app_icon_cache.h"
#include "shell/shell_icon.h"
#include "shell/task_model.h"
#include "shell/task_rules.h"
#include "ui/launchpad_page_ids.h"

#include <gtest/gtest.h>
#include <objbase.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <string>
#include <utility>
#include <vector>

using namespace atrium;

namespace {

IconImage MakeSolidImage(int side, size_t byteOverride = 0)
{
    const size_t bytes = byteOverride ? byteOverride : static_cast<size_t>(side) * static_cast<size_t>(side) * 4;
    return IconImage::FromBgra(side, side, std::vector<uint8_t>(bytes, 0x7F));
}

uint8_t PixelAlpha(const IconImage& img, int x, int y)
{
    return img.Data()[(static_cast<size_t>(y) * static_cast<size_t>(img.width) + static_cast<size_t>(x)) * 4 + 3];
}

bool IsPremultipliedBgra(const IconImage& img)
{
    const size_t total = static_cast<size_t>(img.width) * static_cast<size_t>(img.height);
    const uint8_t* p = img.Data();
    for (size_t i = 0; i < total; ++i) {
        const uint8_t a = p[i * 4 + 3];
        if (p[i * 4 + 0] > a || p[i * 4 + 1] > a || p[i * 4 + 2] > a)
            return false;
    }
    return true;
}

struct ScopedEnvVar {
    const wchar_t* name;
    explicit ScopedEnvVar(const wchar_t* n, const wchar_t* val) : name(n) { SetEnvironmentVariableW(name, val); }
    ~ScopedEnvVar() { SetEnvironmentVariableW(name, nullptr); }
    ScopedEnvVar(const ScopedEnvVar&) = delete;
    ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;
};

struct ScopedCom {
    bool owned = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED));
    ScopedCom() = default;
    ScopedCom(const ScopedCom&) = delete;
    ScopedCom& operator=(const ScopedCom&) = delete;
    ~ScopedCom()
    {
        if (owned)
            CoUninitialize();
    }
};

struct ScopedTempFile {
    std::wstring path;
    explicit ScopedTempFile(std::wstring p = {}) : path(std::move(p)) {}
    ScopedTempFile(const ScopedTempFile&) = delete;
    ScopedTempFile& operator=(const ScopedTempFile&) = delete;
    ~ScopedTempFile()
    {
        if (!path.empty())
            DeleteFileW(path.c_str());
    }
};

bool EndsWithInsensitive(const std::wstring& s, const wchar_t* suffix)
{
    const size_t suffixLen = wcslen(suffix);
    return s.size() >= suffixLen && _wcsicmp(s.c_str() + s.size() - suffixLen, suffix) == 0;
}

bool WriteTempShortcut(const std::wstring& lnkPath, const wchar_t* targetPath, const wchar_t* iconPath, int iconIndex)
{
    IShellLinkW* link = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link))) || !link)
        return false;
    bool ok = true;
    if (targetPath && *targetPath)
        ok = SUCCEEDED(link->SetPath(targetPath));
    if (ok && iconPath && *iconPath)
        ok = SUCCEEDED(link->SetIconLocation(iconPath, iconIndex));
    IPersistFile* file = nullptr;
    if (ok && SUCCEEDED(link->QueryInterface(IID_PPV_ARGS(&file))) && file) {
        ok = SUCCEEDED(file->Save(lnkPath.c_str(), TRUE));
        file->Release();
    } else {
        ok = false;
    }
    link->Release();
    return ok;
}

TEST(IconCacheTest, SharedPixelBufferAndFitToSquare)
{
    // 1. IconImage shared read-only pixels & FitToSquare zero-copy fast path.
    const IconImage orig = MakeSolidImage(64);
    IconImage copy;
    copy = orig;
    const IconImage fitSame = FitToSquare(orig, 64);
    EXPECT_FALSE(orig.Empty()) << "IconImage reports exact byte size";
    EXPECT_EQ(orig.ByteSize(), 64u * 64u * 4u) << "IconImage reports exact byte size";
    EXPECT_EQ(copy.Data(), orig.Data()) << "IconImage copy and same-size FitToSquare share buffer";
    EXPECT_EQ(fitSame.Data(), orig.Data()) << "IconImage copy and same-size FitToSquare share buffer";
}

TEST(IconCacheTest, PriorityLanesAndAheadReplacement)
{
    // 2. Priority lanes: FIFO within tier, Visible > Ahead > Prefetch, and rapid SetAhead replacement.
    AppIconCache cache;
    cache.QueueIcon({L"pf1", 64}, IconJobTier::Prefetch, 100);
    cache.QueueIcon({L"pf2", 64}, IconJobTier::Prefetch, 100);
    cache.SetAhead({L"stale1", L"stale2"}, 64, 100);
    // Flip page before stale1/stale2 ran: replace with adj1/adj2 and promote pf2 to Visible.
    cache.SetAhead({L"adj1", L"adj2"}, 64, 101);
    cache.QueueIcon({L"pf2", 64}, IconJobTier::Visible, 101);

    IconKey popped;
    std::vector<std::wstring> order;
    while (cache.PopNextJob(popped)) {
        order.push_back(popped.first);
        cache.activeJob.reset();
    }
    const std::vector<std::wstring> expectedOrder = {L"pf2", L"adj1", L"adj2", L"pf1"};
    EXPECT_EQ(order, expectedOrder) << "queue must decode Visible first, fresh Ahead next, FIFO Prefetch last, dropping stale Ahead";
}

TEST(IconCacheTest, CacheBytesEvictionAndStaleSweep)
{
    // 3. Incremental cacheBytes accounting, SetVisible no-op short circuit, stale sweep, and 512 / 16 MiB eviction.
    AppIconCache cache;
    for (int i = 0; i < 600; ++i) {
        const std::wstring id = L"app" + std::to_wstring(i);
        cache.liveIds.insert(id);
        cache.InsertIcon({id, 64}, MakeSolidImage(40, 40 * 1024));
    }
    EXPECT_EQ(cache.cacheBytes, 600ULL * 40ULL * 1024ULL) << "cacheBytes tracks inserts accurately";

    // Replace one icon with double size.
    cache.InsertIcon({L"app0", 64}, MakeSolidImage(40, 80 * 1024));
    EXPECT_EQ(cache.cacheBytes, 599ULL * 40ULL * 1024ULL + 80ULL * 1024ULL) << "cacheBytes tracks replacement size delta";

    EXPECT_TRUE(cache.SetVisible(0, {{L"app0", 64}, {L"app1", 64}})) << "first SetVisible returns changed";
    EXPECT_FALSE(cache.SetVisible(0, {{L"app1", 64}, {L"app0", 64}})) << "unchanged visible set short-circuits";
    cache.SetAhead({L"app2"}, 64, 200);

    cache.Prune(true, true, [](const std::wstring&) { return false; });
    EXPECT_LE(cache.icons.size(), kIconCacheMaxCount) << "Prune enforces 16 MiB and 512-entry limits";
    EXPECT_LE(cache.cacheBytes, kIconCacheMaxBytes) << "Prune enforces 16 MiB and 512-entry limits";
    EXPECT_TRUE(cache.icons.contains({L"app0", 64}) && cache.icons.contains({L"app1", 64}) && cache.icons.contains({L"app2", 64}))
        << "visible and narrowed ahead icons stay protected across eviction";
    EXPECT_FALSE(cache.icons.contains({L"app3", 64})) << "oldest unprotected prewarmed entry is evicted";

    // Verify stale sweep updates cacheBytes accurately.
    const size_t beforeSweep = cache.cacheBytes;
    cache.liveIds.erase(L"app599");
    const bool had599 = cache.icons.contains({L"app599", 64});
    cache.Prune(true, true, [](const std::wstring&) { return false; });
    if (had599) {
        EXPECT_EQ(cache.cacheBytes, beforeSweep - 40ULL * 1024ULL) << "stale sweep removes unreferenced icon and subtracts its bytes";
        EXPECT_FALSE(cache.icons.contains({L"app599", 64})) << "stale sweep removes unreferenced icon and subtracts its bytes";
    }
}

TEST(IconCacheTest, LaunchpadSystemExpansion)
{
    // 4. Launchpad #system folder expansion.
    const std::vector<CatalogApp> shown = {{L"A", L"a"}, {L"System", L"#system"}, {L"B", L"b"}};
    std::vector<CatalogApp> sys;
    sys.reserve(12);
    for (int i = 0; i < 12; ++i)
        sys.push_back({L"Sys" + std::to_wstring(i), L"sys" + std::to_wstring(i)});
    const std::vector<std::wstring> pageIds = ExpandLaunchpadPageIds(shown, sys, 0, 10, L"#system");
    ASSERT_EQ(pageIds.size(), 11u) << "ExpandLaunchpadPageIds expands #system into its first 9 apps";
    EXPECT_EQ(pageIds[0], L"a") << "ExpandLaunchpadPageIds expands #system into its first 9 apps";
    EXPECT_EQ(pageIds[1], L"sys0") << "ExpandLaunchpadPageIds expands #system into its first 9 apps";
    EXPECT_EQ(pageIds[9], L"sys8") << "ExpandLaunchpadPageIds expands #system into its first 9 apps";
    EXPECT_EQ(pageIds[10], L"b") << "ExpandLaunchpadPageIds expands #system into its first 9 apps";
}

TEST(IconCacheTest, ClearDropsEverythingForANewIconPack)
{
    const size_t startOwner = size_t(VisibleIconsOwner::Start), launchpadOwner = size_t(VisibleIconsOwner::Launchpad),
                 spotlightOwner = size_t(VisibleIconsOwner::Spotlight);
    AppIconCache cleared;
    cleared.prefetchPx = 48;
    cleared.InsertIcon({L"a", 48}, MakeSolidImage(8));
    cleared.QueueIcon({L"b", 48}, IconJobTier::Visible, 0);
    cleared.SetVisible(startOwner, {{L"a", 48}});
    cleared.SetVisible(launchpadOwner, {{L"b", 48}});
    cleared.SetVisible(spotlightOwner, {{L"c", 48}});
    cleared.failed[{L"c", 48}] = {1, 0};
    cleared.Clear();
    EXPECT_TRUE(cleared.icons.empty() && cleared.failed.empty() && !cleared.HasWork()) << "Clear drops every icon, failure and queued job";
    EXPECT_TRUE(!cleared.activeJob && cleared.cacheBytes == 0 && cleared.prefetchPx == 48)
        << "Clear drops the in-flight job and the bytes, keeping the prefetch size";
    EXPECT_TRUE(cleared.visibleIcons[0].empty() && cleared.visibleIcons[1].empty() && cleared.visibleIcons[2].empty())
        << "Clear drops every owner's visible icons (Start, Launchpad, Spotlight)";
}

TEST(IconCacheTest, IconPackEntriesAndLiveEntries)
{
    EXPECT_TRUE(IsIconPackEntry(kStartKey) && IsIconPackEntry(kLaunchpadKey) && IsIconPackEntry(kSpotlightKey) && IsIconPackEntry(kTrayKey) &&
                IsIconPackEntry(kNotifyKey) && IsIconPackEntry(kStacksKey))
        << "an icon pack replaces the logo, Launchpad, Spotlight, the tray, notifications and the folder stack";
    EXPECT_FALSE(IsIconPackEntry(kStatusKey) || IsIconPackEntry(kImeKey) || IsIconPackEntry(kMusicKey) || IsIconPackEntry(kDesktopKey) ||
                 IsIconPackEntry(kMoreKey) || IsIconPackEntry(kClockKey))
        << "the status ring, input method letter, now-playing bars, Show Desktop, overflow and clock keep their own mark";
}

TEST(IconCacheTest, SquircleMask)
{
    constexpr int kSide = 64;

    // 1. Opaque full-bleed square -> masked, rounded corners, preserved center, premultiplied, idempotent.
    std::vector<uint8_t> solid(static_cast<size_t>(kSide) * kSide * 4);
    for (size_t i = 0; i < static_cast<size_t>(kSide) * kSide; ++i) {
        solid[i * 4 + 0] = 100;
        solid[i * 4 + 1] = 150;
        solid[i * 4 + 2] = 200;
        solid[i * 4 + 3] = 255;
    }
    const IconImage fullBleed = IconImage::FromBgra(kSide, kSide, solid);
    EXPECT_TRUE(IsFullBleedSquareIcon(fullBleed)) << "#135: opaque square icon detected as full-bleed";
    const IconImage masked = ApplySquircleMaskIfFullBleed(fullBleed);
    EXPECT_TRUE(PixelAlpha(masked, 0, 0) == 0 && PixelAlpha(masked, kSide - 1, 0) == 0 && PixelAlpha(masked, 0, kSide - 1) == 0 &&
                PixelAlpha(masked, kSide - 1, kSide - 1) == 0)
        << "#135: squircle mask rounds all four corners";
    const size_t center = (static_cast<size_t>(kSide / 2) * kSide + static_cast<size_t>(kSide / 2)) * 4;
    EXPECT_TRUE(masked.Data()[center + 0] == 100 && masked.Data()[center + 1] == 150 && masked.Data()[center + 2] == 200 && masked.Data()[center + 3] == 255)
        << "#135: squircle mask preserves center pixel";
    EXPECT_TRUE(IsPremultipliedBgra(masked)) << "#135: masked image preserves premultiplied BGRA invariant";
    EXPECT_FALSE(IsFullBleedSquareIcon(masked)) << "#135: masked image is no longer full-bleed";
    const IconImage maskedTwice = ApplySquircleMaskIfFullBleed(masked);
    EXPECT_EQ(maskedTwice.Bytes(), masked.Bytes()) << "#135: ApplySquircleMaskIfFullBleed is idempotent";

    // 2. Non-square image stays byte-identical.
    const IconImage nonSquare = IconImage::FromBgra(kSide, kSide / 2, std::vector<uint8_t>(static_cast<size_t>(kSide) * (kSide / 2) * 4, 255));
    EXPECT_FALSE(IsFullBleedSquareIcon(nonSquare)) << "#135: non-square bitmap left untouched";
    EXPECT_EQ(ApplySquircleMaskIfFullBleed(nonSquare).Bytes(), nonSquare.Bytes()) << "#135: non-square bitmap left untouched";

    // 3. Circular icon stays byte-identical.
    std::vector<uint8_t> circlePx(static_cast<size_t>(kSide) * kSide * 4, 0);
    const float mid = (kSide - 1) * 0.5f;
    for (int y = 0; y < kSide; ++y) {
        for (int x = 0; x < kSide; ++x) {
            const float dx = static_cast<float>(x) - mid;
            const float dy = static_cast<float>(y) - mid;
            if (dx * dx + dy * dy <= 24.f * 24.f) {
                const size_t idx = (static_cast<size_t>(y) * kSide + static_cast<size_t>(x)) * 4;
                circlePx[idx + 0] = circlePx[idx + 1] = circlePx[idx + 2] = circlePx[idx + 3] = 255;
            }
        }
    }
    const IconImage circle = IconImage::FromBgra(kSide, kSide, circlePx);
    EXPECT_FALSE(IsFullBleedSquareIcon(circle)) << "#135: circular bitmap left untouched";
    EXPECT_EQ(ApplySquircleMaskIfFullBleed(circle).Bytes(), circle.Bytes()) << "#135: circular bitmap left untouched";

    // 4. Transparent-border icon stays byte-identical.
    std::vector<uint8_t> borderedPx = solid;
    for (int i = 0; i < kSide; ++i) {
        borderedPx[static_cast<size_t>(i) * 4 + 3] = 0;
        borderedPx[(static_cast<size_t>(kSide - 1) * kSide + static_cast<size_t>(i)) * 4 + 3] = 0;
        borderedPx[(static_cast<size_t>(i) * kSide) * 4 + 3] = 0;
        borderedPx[(static_cast<size_t>(i) * kSide + static_cast<size_t>(kSide - 1)) * 4 + 3] = 0;
    }
    const IconImage bordered = IconImage::FromBgra(kSide, kSide, borderedPx);
    EXPECT_FALSE(IsFullBleedSquareIcon(bordered)) << "#135: transparent-border bitmap left untouched";
    EXPECT_EQ(ApplySquircleMaskIfFullBleed(bordered).Bytes(), bordered.Bytes()) << "#135: transparent-border bitmap left untouched";

    // 5. X-shaped icon (opaque corners, transparent mid-edges) stays byte-identical.
    std::vector<uint8_t> xPx(static_cast<size_t>(kSide) * kSide * 4, 0);
    for (int y = 0; y < kSide; ++y) {
        for (int x = 0; x < kSide; ++x) {
            if (std::abs(x - y) <= 4 || std::abs((kSide - 1 - x) - y) <= 4) {
                const size_t idx = (static_cast<size_t>(y) * kSide + static_cast<size_t>(x)) * 4;
                xPx[idx + 0] = xPx[idx + 1] = xPx[idx + 2] = xPx[idx + 3] = 255;
            }
        }
    }
    const IconImage xShape = IconImage::FromBgra(kSide, kSide, xPx);
    EXPECT_FALSE(IsFullBleedSquareIcon(xShape)) << "#135: X-shaped bitmap left untouched";
    EXPECT_EQ(ApplySquircleMaskIfFullBleed(xShape).Bytes(), xShape.Bytes()) << "#135: X-shaped bitmap left untouched";
}

TEST(IconCacheTest, ExpandEnvPath)
{
    EXPECT_TRUE(ExpandEnvPath(L"").empty()) << "ExpandEnvPath handles empty path";
    const std::wstring plain = L"C:\\Program Files\\Atrium\\app.exe";
    EXPECT_EQ(ExpandEnvPath(plain), plain) << "ExpandEnvPath returns path without '%' unchanged";

    const std::wstring explorer = ExpandEnvPath(L"%SystemRoot%\\explorer.exe");
    EXPECT_TRUE(explorer.find(L'%') == std::wstring::npos && EndsWithInsensitive(explorer, L"\\explorer.exe") && HasEmbeddedExeIcon(explorer))
        << "ExpandEnvPath expands %SystemRoot%\\explorer.exe";

    const std::wstring unset = L"%ATRIUM_UNSET_ENV_VAR_XYZ_987%\\app.exe";
    EXPECT_EQ(ExpandEnvPath(unset), unset) << "ExpandEnvPath leaves unset env placeholder intact";

    const std::wstring longVal(900, L'A');
    ScopedEnvVar env(L"ATRIUM_TEST_LONG_ENV", longVal.c_str());
    const std::wstring expandedLong = ExpandEnvPath(L"%ATRIUM_TEST_LONG_ENV%\\sub\\app.exe");
    EXPECT_EQ(expandedLong, longVal + L"\\sub\\app.exe") << "ExpandEnvPath dynamically expands strings longer than MAX_PATH * 2";
}

TEST(IconCacheTest, VirtualShellTarget)
{
    EXPECT_TRUE(IsVirtualShellTarget(L"shell:AppsFolder\\Microsoft.WindowsCalculator_8wekyb3d8bbwe!App"))
        << "IsVirtualShellTarget detects shell:AppsFolder prefix";
    EXPECT_TRUE(IsVirtualShellTarget(L"SHELL:RecycleBinFolder")) << "IsVirtualShellTarget is case-insensitive for SHELL:";
    EXPECT_TRUE(IsVirtualShellTarget(L"Shell:Desktop")) << "IsVirtualShellTarget is case-insensitive for Shell:";
    EXPECT_TRUE(IsVirtualShellTarget(L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}")) << "IsVirtualShellTarget detects ::{ prefix";

    EXPECT_FALSE(IsVirtualShellTarget(L"")) << "IsVirtualShellTarget rejects empty string";
    EXPECT_FALSE(IsVirtualShellTarget(L"C:\\Windows\\explorer.exe")) << "IsVirtualShellTarget rejects drive path";
    EXPECT_FALSE(IsVirtualShellTarget(L"C:\\shell:AppsFolder\\app.exe")) << "IsVirtualShellTarget requires prefix position";
    EXPECT_FALSE(IsVirtualShellTarget(L"shell")) << "IsVirtualShellTarget rejects bare 'shell' without colon";
    EXPECT_FALSE(IsVirtualShellTarget(L"::")) << "IsVirtualShellTarget rejects bare '::' without '{'";
}

TEST(IconCacheTest, ShellLinkAndPinUsability)
{
    EXPECT_FALSE(PinPathHasUsableIcon(L"")) << "PinPathHasUsableIcon rejects empty path";
    EXPECT_FALSE(PinPathHasUsableIcon(L"C:\\NonExistent\\missing_binary_12345.exe")) << "PinPathHasUsableIcon rejects missing .exe";
    EXPECT_TRUE(PinPathHasUsableIcon(L"%SystemRoot%\\explorer.exe")) << "PinPathHasUsableIcon accepts explorer.exe";
    EXPECT_TRUE(PinPathHasUsableIcon(L"shell:AppsFolder\\SomeApp!App")) << "PinPathHasUsableIcon allows virtual shell target";
    EXPECT_FALSE(PinPathHasUsableIcon(L"C:\\NonExistent\\missing_shortcut_12345.lnk")) << "PinPathHasUsableIcon rejects missing .lnk";

    const ShellLinkInfo nonLink = ReadShellLinkInfo(L"C:\\Windows\\explorer.exe");
    EXPECT_TRUE(!nonLink.loaded && nonLink.targetPath.empty() && nonLink.iconLocation.empty()) << "ReadShellLinkInfo rejects non-.lnk path";

    EXPECT_FALSE(HasUsablePinLinkIcon(ShellLinkInfo{})) << "HasUsablePinLinkIcon rejects unloaded link";
    EXPECT_FALSE(HasUsablePinLinkIcon(ShellLinkInfo{L"C:\\NonExistent\\missing.exe", L"", 0, true}))
        << "HasUsablePinLinkIcon rejects iconless .exe target without custom iconLocation";
    EXPECT_FALSE(HasUsablePinLinkIcon(ShellLinkInfo{L"C:\\NonExistent\\missing.exe", L"C:\\NonExistent\\missing.dll", -1, true}))
        << "HasUsablePinLinkIcon rejects .dll iconLocation without embedded icons";
    EXPECT_TRUE(HasUsablePinLinkIcon(ShellLinkInfo{L"C:\\NonExistent\\missing.exe", L"C:\\Icons\\custom.ico", 0, true}))
        << "HasUsablePinLinkIcon accepts non-PE custom iconLocation";
    EXPECT_TRUE(HasUsablePinLinkIcon(ShellLinkInfo{L"", L"", 0, true})) << "HasUsablePinLinkIcon allows loaded virtual link";

    ScopedCom com;
    const ShellLinkInfo missingLink = ReadShellLinkInfo(L"C:\\NonExistent\\missing_shortcut_12345.lnk");
    EXPECT_FALSE(missingLink.loaded) << "ReadShellLinkInfo returns loaded=false for missing .lnk";

    wchar_t tempDir[MAX_PATH]{};
    const DWORD dirLen = GetTempPathW(ARRAYSIZE(tempDir), tempDir);
    if (dirLen > 0 && dirLen < ARRAYSIZE(tempDir)) {
        const std::wstring base = std::wstring(tempDir) + L"atrium_icon_test_" + std::to_wstring(GetCurrentProcessId());
        ScopedTempFile lnkWithTarget{base + L"_target.lnk"};
        if (WriteTempShortcut(lnkWithTarget.path, L"%SystemRoot%\\explorer.exe", L"%SystemRoot%\\System32\\imageres.dll", -109)) {
            const ShellLinkInfo info = ReadShellLinkInfo(lnkWithTarget.path);
            EXPECT_TRUE(info.loaded) << "ReadShellLinkInfo loads created .lnk";
            EXPECT_TRUE(info.targetPath.find(L'%') == std::wstring::npos && EndsWithInsensitive(info.targetPath, L"\\explorer.exe"))
                << "ReadShellLinkInfo expands targetPath";
            EXPECT_TRUE(info.iconLocation.find(L'%') == std::wstring::npos && EndsWithInsensitive(info.iconLocation, L"\\imageres.dll"))
                << "ReadShellLinkInfo expands iconLocation";
            EXPECT_EQ(info.iconIndex, -109) << "ReadShellLinkInfo preserves negative iconIndex";
            EXPECT_EQ(AppExecutable(lnkWithTarget.path), info.targetPath) << "AppExecutable matches ReadShellLinkInfo.targetPath";
            EXPECT_TRUE(HasUsablePinLinkIcon(info) && PinPathHasUsableIcon(lnkWithTarget.path)) << "PinPathHasUsableIcon accepts valid .lnk";
        }

        ScopedTempFile lnkIconOnly{base + L"_icononly.lnk"};
        if (WriteTempShortcut(lnkIconOnly.path, nullptr, L"%SystemRoot%\\System32\\imageres.dll", -109)) {
            const ShellLinkInfo info = ReadShellLinkInfo(lnkIconOnly.path);
            EXPECT_TRUE(info.loaded && info.targetPath.empty() && EndsWithInsensitive(info.iconLocation, L"\\imageres.dll") && info.iconIndex == -109)
                << "ReadShellLinkInfo preserves custom iconLocation when targetPath is empty";
            EXPECT_TRUE(HasUsablePinLinkIcon(info) && PinPathHasUsableIcon(lnkIconOnly.path))
                << "PinPathHasUsableIcon accepts .lnk with custom iconLocation even without targetPath";
        }
    }
}

TEST(IconCacheTest, UnplatedAssetPick)
{
    const std::vector<std::wstring> names = {
        L"StoreLogo.scale-100.png",
        L"Square44x44Logo.scale-200.png",
        L"Square44x44Logo.targetsize-16.png",
        L"Square44x44Logo.targetsize-64.png",
        L"Square44x44Logo.targetsize-16_altform-unplated.png",
        L"Square44x44Logo.targetsize-64_altform-unplated.png",
        L"Square44x44Logo.targetsize-256_altform-unplated.png",
        L"Square44x44Logo.targetsize-48_altform-lightunplated.png",
        L"Square44x44Logo.targetsize-96_altform-unplated_contrast-black.png",
    };
    EXPECT_EQ(PickUnplatedAsset(names, L"Square44x44Logo", 48), 5) << "unplated: smallest unplated asset covering the size";
    EXPECT_EQ(PickUnplatedAsset(names, L"Square44x44Logo", 16), 4) << "unplated: exact size";
    EXPECT_EQ(PickUnplatedAsset(names, L"Square44x44Logo", 512), 6) << "unplated: largest when none covers the size";
    EXPECT_EQ(PickUnplatedAsset({L"Square44x44Logo.targetsize-48_altform-lightunplated.png"}, L"Square44x44Logo", 32), 0)
        << "unplated: lightunplated when it is the only transparent one";
    EXPECT_EQ(PickUnplatedAsset({L"Square44x44Logo.targetsize-64.png", L"Square44x44Logo.scale-200.png"}, L"Square44x44Logo", 32), -1)
        << "unplated: plated assets never qualify";
    EXPECT_EQ(PickUnplatedAsset({L"SmallTile.targetsize-64_altform-unplated.png"}, L"Square44x44Logo", 32), -1) << "unplated: another logo's asset";
}

TEST(IconCacheTest, RejectsTransparentHIconAndInstalledPwaLiveIconPriority)
{
    EXPECT_FALSE(HasVisibleIconPixels(IconImage{})) << "empty image has no visible pixels";
    const IconImage allZero = IconImage::FromBgra(16, 16, std::vector<uint8_t>(16u * 16u * 4u, 0));
    EXPECT_FALSE(HasVisibleIconPixels(allZero)) << "all-transparent bitmap has no visible pixels";
    std::vector<uint8_t> onePx(16u * 16u * 4u, 0);
    onePx[3] = 255;
    EXPECT_TRUE(HasVisibleIconPixels(IconImage::FromBgra(16, 16, std::move(onePx)))) << "single non-zero alpha pixel is visible";

    // Build an all-transparent 16x16 color+mask HICON (0 color bits + all-1s AND mask).
    HDC dc = GetDC(nullptr);
    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(bi);
    bi.bV5Width = 16;
    bi.bV5Height = -16;
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;
    void* bits = nullptr;
    HBITMAP colorBmp = CreateDIBSection(dc, reinterpret_cast<const BITMAPINFO*>(&bi), DIB_RGB_COLORS, &bits, nullptr, 0);
    std::vector<uint16_t> maskBytes(16, 0xFFFF); // 16 rows * 16px, WORD-aligned, all 1s = transparent
    HBITMAP maskBmp = CreateBitmap(16, 16, 1, 1, maskBytes.data());
    ReleaseDC(nullptr, dc);
    ASSERT_TRUE(colorBmp && maskBmp && bits);
    ICONINFO ii{TRUE, 0, 0, maskBmp, colorBmp};
    HICON blankIcon = CreateIconIndirect(&ii);
    ASSERT_NE(blankIcon, nullptr);
    IconImage decoded;
    EXPECT_FALSE(HIconToImage(blankIcon, decoded)) << "#368: HIconToImage rejects all-transparent HICON";
    EXPECT_TRUE(decoded.Empty()) << "#368: rejected transparent HICON leaves output empty";
    DestroyIcon(blankIcon);

    // Draw one opaque pixel and clear its AND mask bit: HIconToImage must accept it.
    static_cast<uint32_t*>(bits)[0] = 0xFFFF0000u;
    maskBytes[0] = 0x7FFF;
    SetBitmapBits(maskBmp, static_cast<DWORD>(maskBytes.size() * sizeof(uint16_t)), maskBytes.data());
    HICON visibleIcon = CreateIconIndirect(&ii);
    ASSERT_NE(visibleIcon, nullptr);
    EXPECT_TRUE(HIconToImage(visibleIcon, decoded)) << "#368: HIconToImage accepts non-transparent HICON";
    EXPECT_TRUE(HasVisibleIconPixels(decoded)) << "#368: decoded visible HICON has visible pixels";
    DestroyIcon(visibleIcon);
    DeleteObject(colorBmp);
    DeleteObject(maskBmp);

    // #357/#368: Installed _crx_ / --app-id= PWAs must not enter transient siteWindow live WM_GETICON priority.
    EXPECT_TRUE(IsInstalledWebApp(L"Chrome._crx_hnpfjngllnobngcgfapefoaidbinmjnm"));
    EXPECT_TRUE(IsInstalledWebApp(L"MSEdge._crx_abcd"));
    EXPECT_TRUE(IsInstalledWebApp(L"", L"\"chrome.exe\" --app-id=hnpfjngllnobngcgfapefoaidbinmjnm"));
    EXPECT_FALSE(IsInstalledWebApp(L"", L"\"chrome.exe\" --app=https://example.com"));
    EXPECT_FALSE(ShouldUseSiteWindowLiveIcon(true, L"Chrome._crx_hnpfjngllnobngcgfapefoaidbinmjnm", L""));
    EXPECT_FALSE(ShouldUseSiteWindowLiveIcon(true, L"Chrome._crx_hnpfjngllnobngcgfapefoaidbinmjnm", L"C:\\Chrome\\chrome.exe,0"));
    EXPECT_FALSE(ShouldUseSiteWindowLiveIcon(true, L"MSEdge._crx_abcd", L"Edge Profile.ico,0"));
    EXPECT_FALSE(ShouldUseSiteWindowLiveIcon(true, L"custom.aumid", L"C:\\Edge\\msedge.exe,0", {}, true));
    EXPECT_TRUE(ShouldUseSiteWindowLiveIcon(true, L"", L"C:\\Edge\\msedge.exe,0"));
    EXPECT_FALSE(ShouldUseSiteWindowLiveIcon(true, L"", L"C:\\WebApps\\Custom.ico,0"));
    detail::TaskIconSource siteSrc{L"custom.aumid", L"", L"C:\\Edge\\msedge.exe", L"C:\\Edge\\msedge.exe,0", L"", true, false, {}};
    detail::TaskIconSource pwaSrc = siteSrc;
    pwaSrc.installedWebApp = true;
    EXPECT_NE(siteSrc.Signature(), pwaSrc.Signature());
    const PinnedApp pwaPin{L"CustomPWA", L"C:\\Edge\\msedge.exe", L"--app-id=abcd1234", L"custom.aumid"};
    const detail::TaskPin resolvedPwaPin = detail::ResolveTaskPin(pwaPin);
    EXPECT_TRUE(resolvedPwaPin.webApp);
    EXPECT_TRUE(resolvedPwaPin.installedWebApp);
}

TEST(IconCacheTest, LoadEmbeddedExeIconSafeValidatesPathsAndExtractsLocalExe)
{
    IconImage img;
    EXPECT_FALSE(LoadEmbeddedExeIconSafe(L"", 64, img));
    EXPECT_FALSE(LoadEmbeddedExeIconSafe(L"notepad.exe", 64, img));
    EXPECT_FALSE(LoadEmbeddedExeIconSafe(L"C:\\Windows\\System32\\shell32.dll", 64, img));
    EXPECT_FALSE(LoadEmbeddedExeIconSafe(L"\\\\localhost\\c$\\Windows\\explorer.exe", 64, img));
    EXPECT_FALSE(LoadEmbeddedExeIconSafe(L"\\\\?\\UNC\\localhost\\c$\\Windows\\explorer.exe", 64, img));
    EXPECT_FALSE(LoadEmbeddedExeIconSafe(L"C:\\__nonexistent_atrium_dir__\\missing.exe", 64, img));

    wchar_t tempDir[MAX_PATH]{};
    const DWORD tempLen = GetTempPathW(ARRAYSIZE(tempDir), tempDir);
    ASSERT_GT(tempLen, 0u);
    const std::wstring txtPath = std::wstring(tempDir) + L"atrium_safe_icon_test_" + std::to_wstring(GetCurrentProcessId()) + L".txt";
    const ScopedTempFile cleanupTxt(txtPath);
    {
        HANDLE f = CreateFileW(txtPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        ASSERT_NE(f, INVALID_HANDLE_VALUE);
        CloseHandle(f);
    }
    EXPECT_FALSE(LoadEmbeddedExeIconSafe(txtPath, 64, img));

    wchar_t winDir[MAX_PATH]{};
    const UINT winLen = GetSystemWindowsDirectoryW(winDir, ARRAYSIZE(winDir));
    ASSERT_GT(winLen, 0u);
    const std::wstring explorerExe = std::wstring(winDir, winLen) + L"\\explorer.exe";
    ASSERT_NE(GetFileAttributesW(explorerExe.c_str()), INVALID_FILE_ATTRIBUTES);

    EXPECT_FALSE(LoadEmbeddedExeIconSafe(explorerExe, 0, img));
    EXPECT_FALSE(LoadEmbeddedExeIconSafe(explorerExe, -1, img));

    ASSERT_TRUE(LoadEmbeddedExeIconSafe(explorerExe, 64, img));
    EXPECT_EQ(img.width, 64);
    EXPECT_EQ(img.height, 64);
    EXPECT_TRUE(HasVisibleIconPixels(img));
    EXPECT_TRUE(IsPremultipliedBgra(img));

    std::wstring lowerExplorer = explorerExe;
    std::ranges::transform(lowerExplorer, lowerExplorer.begin(), [](wchar_t c) { return wchar_t(towlower(c)); });
    IconImage lowerImg;
    ASSERT_TRUE(LoadEmbeddedExeIconSafe(lowerExplorer, 64, lowerImg));
    EXPECT_EQ(lowerImg.width, 64);
    EXPECT_EQ(lowerImg.height, 64);
    EXPECT_TRUE(HasVisibleIconPixels(lowerImg));
}

TEST(IconCacheTest, RejectsMalformedIconImageDimensionsAndSizes)
{
    const std::vector<uint8_t> buf(256, 0xFF);
    const IconImage zeroW(0, 8, buf);
    EXPECT_TRUE(zeroW.Empty());
    EXPECT_EQ(zeroW.width, 0);
    EXPECT_EQ(zeroW.height, 0);
    EXPECT_EQ(zeroW.Data(), nullptr);
    EXPECT_EQ(zeroW.ByteSize(), 0u);

    const IconImage negW(-4, 8, buf);
    EXPECT_TRUE(negW.Empty());
    EXPECT_EQ(negW.Data(), nullptr);

    const IconImage zeroH = IconImage::FromBgra(8, 0, buf);
    EXPECT_TRUE(zeroH.Empty());

    const IconImage negH = IconImage::FromBgra(8, -2, buf);
    EXPECT_TRUE(negH.Empty());

    // 16x16 BGRA requires 1024 bytes; 1023 bytes must be rejected.
    const IconImage shortBuf = IconImage::FromBgra(16, 16, std::vector<uint8_t>(16u * 16u * 4u - 1u, 0xAA));
    EXPECT_TRUE(shortBuf.Empty());
    EXPECT_EQ(shortBuf.width, 0);
    EXPECT_EQ(shortBuf.height, 0);
    EXPECT_EQ(shortBuf.Data(), nullptr);
    EXPECT_EQ(shortBuf.ByteSize(), 0u);

    // Overflowing dimensions with small buffer must be rejected.
    const IconImage hugeDims = IconImage::FromBgra(100000, 100000, buf);
    EXPECT_TRUE(hugeDims.Empty());

    // Exact byte size is accepted.
    const IconImage exact = IconImage::FromBgra(4, 4, std::vector<uint8_t>(4u * 4u * 4u, 0xFF));
    EXPECT_FALSE(exact.Empty());
    EXPECT_EQ(exact.width, 4);
    EXPECT_EQ(exact.height, 4);
    EXPECT_EQ(exact.ByteSize(), 64u);
}

} // namespace

int main(int argc, char** argv)
{
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
