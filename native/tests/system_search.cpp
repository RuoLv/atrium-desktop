#include "shell/system_search.h"
#include "ui/start_menu_sort.h"

#include <gtest/gtest.h>
#include <shlwapi.h>
#include <winrt/base.h>

#include <algorithm>

using namespace atrium;
using namespace atrium::system_search_detail;

namespace {

std::vector<CatalogApp> Parse(const std::string& xml, const SettingNames& names = {})
{
    winrt::com_ptr<IStream> stream;
    stream.attach(SHCreateMemStream(reinterpret_cast<const BYTE*>(xml.data()), UINT(xml.size())));
    return ReadSettingsXml(stream.get(), names, L"C:\\Windows");
}

const std::string kXml = R"xml(<PCSettings>
<SearchableContent><Filename>AAA_SettingsPageDevices</Filename><SettingIdentity><SettingPaths><Path>
<PageID>SettingsPageDevices</PageID>
</Path></SettingPaths></SettingIdentity><SettingInformation><Description>蓝牙设置</Description>
<HighKeywords>Bluetooth; wireless devices</HighKeywords></SettingInformation></SearchableContent>
<SearchableContent><Filename>AccountEnvironment</Filename><ApplicationInformation>
<DeepLink>%windir%\system32\rundll32.exe sysdm.cpl,EditEnvironmentVariables</DeepLink>
</ApplicationInformation><SettingInformation><Description>账户环境变量</Description></SettingInformation></SearchableContent>
<SearchableContent><Filename>Sound</Filename><ApplicationInformation><DeepLink>Microsoft.Sound\2</DeepLink>
</ApplicationInformation><SettingInformation><Description>声音</Description></SettingInformation></SearchableContent>
</PCSettings>)xml";

const CatalogApp* ById(const std::vector<CatalogApp>& apps, std::wstring_view id)
{
    const auto found = std::ranges::find_if(apps, [&](const CatalogApp& app) { return app.id == id; });
    return found == apps.end() ? nullptr : &*found;
}

} // namespace

TEST(SystemSearchTest, PagesAndClassicTasks)
{
    const auto apps = Parse(kXml);
    ASSERT_EQ(apps.size(), 3u) << "the page and the two classic control-panel tasks";
    const CatalogApp* page = ById(apps, L"system-setting:AAA_SettingsPageDevices");
    ASSERT_NE(page, nullptr);
    EXPECT_EQ(CatalogLaunchRequest(*page).target, L"ms-settings:bluetooth");
    for (const auto* query : {L"蓝牙", L"ly", L"BLUETOOTH"})
        EXPECT_TRUE(AppCatalog::Matches(*page, query)) << "a page matches its name, initials and aliases";
    EXPECT_FALSE(AppCatalog::Matches(*page, L"wireless")) << "Windows' broad keywords do not inflate results";
    EXPECT_FALSE(AppCatalog::Matches(*page, L"AAA_SettingsPage")) << "internal ids are not search words";
    EXPECT_TRUE(SystemSearchIconTarget(*page).starts_with(L"shell:AppsFolder\\")) << "a page shows the Settings app's icon";
    const CatalogApp* environment = ById(apps, L"system-setting:AccountEnvironment");
    ASSERT_NE(environment, nullptr);
    const auto classic = CatalogLaunchRequest(*environment);
    EXPECT_TRUE(classic.kind == LaunchTargetKind::Executable && classic.parameters == L"sysdm.cpl,EditEnvironmentVariables")
        << "a classic command keeps its arguments apart from its executable";
    const CatalogApp* sound = ById(apps, L"system-setting:Sound");
    ASSERT_NE(sound, nullptr);
    EXPECT_EQ(CatalogLaunchRequest(*sound).parameters, L"/name Microsoft.Sound /page 2") << "a canonical control-panel name and tab";
}

TEST(SystemSearchTest, WindowsListsAreSearchedWhole)
{
    CatalogApp panel{L"Sound", L"::{26EE0668-A00A-44D7-9371-BEB064C98683}\\0\\::{F2DDFC82-8F12-4CDD-B7DC-D4FE1425AA4D}"};
    panel.searchOnly = true;
    EXPECT_TRUE(IsPrimarySystemSearchApp(panel)) << "every Control Panel item";
    CatalogApp tool{L"Services", L"C:\\ProgramData\\Microsoft\\Windows\\Start Menu\\Programs\\Administrative Tools\\Services.lnk"};
    tool.searchOnly = true;
    EXPECT_TRUE(IsPrimarySystemSearchApp(tool)) << "every Windows Tools shortcut";
    CatalogApp place{L"Recycle Bin", L"shell:RecycleBinFolder", {}, L"shell:RecycleBinFolder"};
    place.searchOnly = true;
    EXPECT_TRUE(IsPrimarySystemSearchApp(place)) << "Windows' places";
    const auto request = CatalogLaunchRequest(place);
    EXPECT_TRUE(request.kind == LaunchTargetKind::Uri && request.target == L"shell:RecycleBinFolder") << "a place opens by its shell: name";
    CatalogApp troubleshooter{L"Bluetooth troubleshooting", L"system-setting:Classic_troubleshooter", {}, L"C:\\Windows\\System32\\msdt.exe"};
    troubleshooter.searchOnly = true;
    EXPECT_FALSE(IsPrimarySystemSearchApp(troubleshooter)) << "classic tasks other than the common tools stay out";
}

TEST(SystemSearchTest, RestoredPlacesKeepTheirShellNamesWithoutSearchMetadata)
{
    for (const auto* id : {L"shell:MyComputerFolder", L"shell:RecycleBinFolder", L"shell:ControlPanelFolder", L"shell:NetworkPlacesFolder"}) {
        const CatalogApp restored{L"Place", id};
        const auto request = CatalogLaunchRequest(restored);
        EXPECT_EQ(request.target, id);
        EXPECT_EQ(request.kind, LaunchTargetKind::Uri);
    }
}

TEST(SystemSearchTest, PagesOpeningTheSameUriAreOneResult)
{
    CatalogApp devices{L"Bluetooth & devices", L"system-setting:AAA_SettingsPageDevices", {}, L"ms-settings:bluetooth"};
    devices.searchOnly = true;
    CatalogApp legacy{L"Bluetooth", L"system-setting:AAA_SettingsPagePCSystemBluetooth", {}, L"ms-settings:bluetooth"};
    legacy.searchOnly = true;
    std::vector<CatalogApp> results{devices, legacy};
    DeduplicateSystemSearchResults(results);
    ASSERT_EQ(results.size(), 1u);
    EXPECT_EQ(results[0].id, devices.id) << "the first stays";
}

TEST(SystemSearchTest, MergingAndAllApps)
{
    CatalogApp existing{L"Existing tool", L"existing-id", {}, L"C:\\Windows\\tool.exe"};
    CatalogApp extra{L"系统工具", L"system-setting:tool", {}, L"c:\\windows\\TOOL.EXE"};
    extra.searchOnly = true;
    extra.searchAliases = {L"管理工具"};
    std::vector<CatalogApp> apps{existing};
    MergeSystemSearchApps(apps, {extra});
    MergeSystemSearchApps(apps, {extra});
    EXPECT_TRUE(apps.size() == 2 && apps[0].id == existing.id && !apps[0].searchOnly && apps[0].searchAliases.size() == 2)
        << "Repeated refresh preserves both stable IDs and enriches the ordinary app";
    EXPECT_TRUE(AppCatalog::Matches(apps[0], L"管理工具")) << "Merged aliases participate in app searches";
    extra.id += L":other-page";
    extra.args = L"/different-page";
    MergeSystemSearchApps(apps, {extra});
    EXPECT_TRUE(apps.size() == 3) << "Different setting IDs and command arguments remain distinct";
    struct Row {
        wchar_t letter;
        int folder;
        CatalogApp app;
    };
    struct Tile {
        bool folder;
        std::wstring name;
    };
    auto rows = BuildStartMenuAllAppsRows<Row>(std::vector<Tile>{}, apps, [](const auto&) { return false; });
    EXPECT_TRUE(std::ranges::count_if(rows, [](const Row& r) { return !r.letter; }) == 1) << "Search-only settings stay out of All apps";
    rows = BuildStartMenuAllAppsRows<Row>(std::vector<Tile>{}, apps, [&](const auto& id) { return id == extra.id; });
    EXPECT_TRUE(std::ranges::any_of(rows, [](const Row& r) { return r.letter == kStartMenuHiddenHead; })) << "Hidden settings remain recoverable";
}

TEST(SystemSearchTest, ExistingLaunches)
{
    CatalogApp shortcut{L"Profile", L"C:\\Apps\\Profile.lnk", {}, L"C:\\Apps\\browser.exe", L"--profile=one"};
    EXPECT_TRUE(CatalogLaunchRequest(shortcut).parameters.empty()) << "Shortcut launch does not duplicate stored arguments";
    EXPECT_TRUE(CatalogLaunchRequest(shortcut).kind == LaunchTargetKind::Shortcut) << "Shortcut stays a shortcut";
    shortcut.workDir = L"D:\\Project data";
    EXPECT_TRUE(CatalogLaunchRequest(shortcut).workingDirectory == shortcut.workDir) << "Upstream shortcut Start-in directory is preserved";
    CatalogApp direct{L"Tool", L"C:\\Windows\\tool.exe", {}, L"C:\\Windows\\tool.exe", L"/page one"};
    EXPECT_TRUE(CatalogLaunchRequest(direct).parameters == direct.args) << "Direct executable retains arguments";
    direct.workDir = L"D:\\Project data";
    EXPECT_TRUE(CatalogLaunchRequest(direct).workingDirectory == direct.workDir) << "Direct executable preserves explicit working directory";
    CatalogApp packaged{L"App", L"Vendor.App!App"};
    EXPECT_TRUE(CatalogLaunchRequest(packaged).target == L"shell:AppsFolder\\Vendor.App!App") << "Ordinary AppsFolder launch is preserved";
}
