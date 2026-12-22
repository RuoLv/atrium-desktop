#include "shell/system_search.h"

#include "localization.h"
#include "log.h"
#include "shell/app_catalog_rules.h"

#include <knownfolders.h>
#include <propkey.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <winrt/base.h>

#include <algorithm>

namespace atrium {
namespace {

std::wstring ShellName(IShellItem* item, SIGDN kind)
{
    PWSTR value = nullptr;
    std::wstring result;
    if (SUCCEEDED(item->GetDisplayName(kind, &value)) && value)
        result = value;
    CoTaskMemFree(value);
    return result;
}

std::wstring Property(IShellItem2* item, const PROPERTYKEY& key)
{
    PWSTR value = nullptr;
    std::wstring result;
    if (SUCCEEDED(item->GetString(key, &value)) && value)
        result = value;
    CoTaskMemFree(value);
    return result;
}

std::wstring ShortcutWorkingDirectory(const std::wstring& path)
{
    winrt::com_ptr<IShellLinkW> link;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(link.put()))))
        return {};
    auto file = link.try_as<IPersistFile>();
    if (!file || FAILED(file->Load(path.c_str(), STGM_READ)))
        return {};
    wchar_t directory[32768]{};
    if (FAILED(link->GetWorkingDirectory(directory, int(std::size(directory)))))
        return {};
    return ExpandKnownEnvFolders(directory);
}

void ReadShellTools(REFKNOWNFOLDERID folderId, bool controlPanel, std::vector<CatalogApp>& apps)
{
    winrt::com_ptr<IShellItem> folder;
    winrt::com_ptr<IEnumShellItems> items;
    if (FAILED(SHGetKnownFolderItem(folderId, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(folder.put()))) ||
        FAILED(folder->BindToHandler(nullptr, BHID_EnumItems, IID_PPV_ARGS(items.put()))))
        return;
    for (;;) {
        winrt::com_ptr<IShellItem> item;
        if (items->Next(1, item.put(), nullptr) != S_OK)
            break;
        CatalogApp app;
        app.name = ShellName(item.get(), SIGDN_NORMALDISPLAY);
        app.id = ShellName(item.get(), controlPanel ? SIGDN_DESKTOPABSOLUTEPARSING : SIGDN_FILESYSPATH);
        if (app.name.empty() || app.id.empty())
            continue;
        if (!controlPanel && !FoldCatalogText(app.id).ends_with(L".lnk"))
            continue;
        app.system = app.searchOnly = true;
        if (controlPanel) {
            app.target = L"shell:" + app.id;
        } else if (auto props = item.try_as<IShellItem2>()) {
            app.target = Property(props.get(), PKEY_Link_TargetParsingPath);
            app.args = Property(props.get(), PKEY_Link_Arguments);
            app.workDir = ShortcutWorkingDirectory(app.id);
        }
        if (IsCatalogTargetMissing(app.target))
            continue;
        const wchar_t* filename = PathFindFileNameW(app.id.c_str());
        if (!controlPanel)
            app.searchAliases.emplace_back(filename, wcslen(filename) - 4);
        apps.push_back(std::move(app));
    }
}

// Windows' places, as File Explorer's navigation pane shows them: named and drawn by Windows, opened by their
// documented shell: names.
void ReadPlaces(std::vector<CatalogApp>& apps)
{
    struct Place {
        const KNOWNFOLDERID* folder;
        const wchar_t* shellName;
    };
    constexpr Place kPlaces[] = {
        {&FOLDERID_ComputerFolder, L"shell:MyComputerFolder"},
        {&FOLDERID_RecycleBinFolder, L"shell:RecycleBinFolder"},
        {&FOLDERID_NetworkFolder, L"shell:NetworkPlacesFolder"},
        {&FOLDERID_ControlPanelFolder, L"shell:ControlPanelFolder"},
        {&FOLDERID_UsersLibraries, L"shell:Libraries"},
        {&FOLDERID_Profile, L"shell:Profile"},
        {&FOLDERID_Desktop, L"shell:Desktop"},
        {&FOLDERID_Downloads, L"shell:Downloads"},
        {&FOLDERID_Documents, L"shell:Personal"},
        {&FOLDERID_Pictures, L"shell:My Pictures"},
        {&FOLDERID_Music, L"shell:My Music"},
        {&FOLDERID_Videos, L"shell:My Video"},
    };
    for (const Place& place : kPlaces) {
        winrt::com_ptr<IShellItem> item;
        if (FAILED(SHGetKnownFolderItem(*place.folder, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(item.put()))))
            continue;
        CatalogApp app;
        app.name = ShellName(item.get(), SIGDN_NORMALDISPLAY);
        if (app.name.empty())
            continue;
        app.id = app.target = place.shellName;
        app.system = app.searchOnly = true;
        apps.push_back(std::move(app));
    }
}

bool SameLaunch(const CatalogApp& a, const CatalogApp& b)
{
    if (_wcsicmp(a.id.c_str(), b.id.c_str()) == 0)
        return true;
    if (a.args != b.args || a.target.empty() || b.target.empty())
        return false;
    return NormalizeCatalogPath(a.target) == NormalizeCatalogPath(b.target) && NormalizeCatalogPath(a.workDir) == NormalizeCatalogPath(b.workDir);
}

} // namespace

std::vector<CatalogApp> ReadSystemSearchApps()
{
    auto apps = system_search_detail::ReadWindowsSettings();
    ReadShellTools(FOLDERID_ControlPanelFolder, true, apps);
    ReadShellTools(FOLDERID_CommonAdminTools, false, apps);
    ReadShellTools(FOLDERID_AdminTools, false, apps);
    ReadPlaces(apps);
    // Recovery entries for systems without a populated settings index or Tools shortcuts.
    wchar_t directory[MAX_PATH]{};
    UINT length = GetWindowsDirectoryW(directory, MAX_PATH);
    if (length && length < MAX_PATH) {
        const std::wstring path = std::wstring(directory, length) + L"\\regedit.exe";
        if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
            CatalogApp app{Tr(L"Registry Editor"), path, {}, path};
            app.system = app.searchOnly = true;
            app.searchAliases = {L"Registry Editor", L"regedit", L"注册表编辑器"};
            MergeSystemSearchApps(apps, {app});
        }
    }
    length = GetSystemDirectoryW(directory, MAX_PATH);
    if (length && length < MAX_PATH) {
        const std::wstring path = std::wstring(directory, length) + L"\\SystemPropertiesAdvanced.exe";
        if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
            CatalogApp app{Tr(L"Edit the system environment variables"), path, {}, path};
            app.system = app.searchOnly = true;
            app.searchAliases = {L"Environment variables", L"环境变量", L"高级系统设置", L"System properties"};
            MergeSystemSearchApps(apps, {app});
        }
    }
    Log(L"catalog: %zu Windows settings and system tools", apps.size());
    return apps;
}

void MergeSystemSearchApps(std::vector<CatalogApp>& apps, const std::vector<CatalogApp>& extra)
{
    auto enrich = [](CatalogApp& existing, const CatalogApp& app) {
        auto aliases = app.searchAliases;
        aliases.push_back(app.name);
        for (const auto& alias : aliases)
            if (!alias.empty() && std::ranges::find(existing.searchAliases, alias) == existing.searchAliases.end())
                existing.searchAliases.push_back(alias);
    };
    for (const auto& app : extra) {
        auto found = std::ranges::find_if(apps, [&](const CatalogApp& existing) { return _wcsicmp(existing.id.c_str(), app.id.c_str()) == 0; });
        if (found != apps.end()) {
            enrich(*found, app);
            continue;
        }
        // Pins persist IDs, not launch paths. Keep every identity even when a
        // newly installed shortcut opens the same tool; deduplicate only results.
        for (auto& existing : apps)
            if (SameLaunch(existing, app))
                enrich(existing, app);
        apps.push_back(app);
    }
    SortCatalogApps(apps);
}

LaunchRequest CatalogLaunchRequest(const CatalogApp& app)
{
    LaunchRequest req;
    if (app.searchOnly && StartsWithCaseInsensitive(app.id, L"shell:")) { // a Windows place (ReadPlaces)
        req.target = app.id;
        req.kind = LaunchTargetKind::Uri;
    } else if (app.searchOnly && !app.aumid.empty()) {
        req.target = app.aumid;
        req.parameters = app.args;
        req.kind = LaunchTargetKind::AppUserModelId;
    } else if (app.searchOnly && app.id.starts_with(L"system-setting:")) {
        req.target = app.target;
        req.parameters = app.args;
        req.kind = app.target.starts_with(L"shell:") || app.target.starts_with(L"ms-settings:") ? LaunchTargetKind::Uri : LaunchTargetKind::Executable;
    } else {
        const CatalogLaunchSpec spec = BuildCatalogLaunchSpec(app);
        req.target = spec.target;
        req.parameters = spec.parameters;
        req.workingDirectory = spec.workingDirectory;
        req.kind = spec.isShortcut   ? LaunchTargetKind::Shortcut :
                   spec.isUri        ? LaunchTargetKind::Uri :
                   spec.isExecutable ? LaunchTargetKind::Executable :
                                       LaunchTargetKind::AppUserModelId;
    }
    if (app.searchOnly && req.kind == LaunchTargetKind::Executable)
        req.workingDirectory = ResolveCatalogWorkingDir(app.workDir, app.target);
    req.privilege = LaunchPrivilege::ShellDefault;
    req.preferExplorerShell = req.kind != LaunchTargetKind::Uri && (req.kind != LaunchTargetKind::AppUserModelId || req.parameters.empty());
    return req;
}

std::wstring SystemSearchIconTarget(const CatalogApp& app)
{
    if (app.target.starts_with(L"ms-settings:"))
        return std::wstring(L"shell:AppsFolder\\") + system_search_detail::kSettingsApp;
    if (!app.aumid.empty())
        return L"shell:AppsFolder\\" + app.aumid;
    if (app.id.starts_with(L"system-setting:"))
        return app.target;
    return app.id.starts_with(L"::{") ? L"shell:" + app.id : app.id;
}

} // namespace atrium
