// Reads, modifies and watches Windows' recent files via Explorer Home (shell:::{679F85CB-...}),
// falling back to FOLDERID_Recent .lnk shortcuts only when the shell list is unavailable.
#include "shell/recent_files.h"

#include "log.h"
#include "win32_path.h"

#include <windows.h>
#include <knownfolders.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <propsys.h>
#include <propkey.h>
#include <winrt/base.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cwctype>
#include <thread>
#include <unordered_set>

namespace atrium::recent {

namespace {

constexpr wchar_t kHomeNamespace[] = L"shell:::{679F85CB-0220-4080-B29B-5540CC05AAB6}";
constexpr DWORD kWatchFilter = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE;
constexpr DWORD kWatchSettleMs = 200;

struct LinkFile {
    std::wstring fullPath;
    int64_t modified = 0;
};

struct StaComScope {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    StaComScope() = default;
    StaComScope(const StaComScope&) = delete;
    StaComScope& operator=(const StaComScope&) = delete;
    ~StaComScope()
    {
        if (SUCCEEDED(hr))
            CoUninitialize();
    }
};

struct ScopedMenu {
    HMENU handle = nullptr;
    ScopedMenu() : handle(CreatePopupMenu()) {}
    ScopedMenu(const ScopedMenu&) = delete;
    ScopedMenu& operator=(const ScopedMenu&) = delete;
    ~ScopedMenu()
    {
        if (handle)
            DestroyMenu(handle);
    }
};

int64_t FileTimeToInt64(const FILETIME& ft) { return static_cast<int64_t>((static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime); }

std::wstring NormalizeSlashes(std::wstring_view path)
{
    std::wstring out(path);
    if (!out.starts_with(L"\\\\?\\") && !out.starts_with(L"\\\\.\\")) {
        for (wchar_t& ch : out) {
            if (ch == L'/')
                ch = L'\\';
        }
    }
    return out;
}

std::wstring NormalizeCompareKey(std::wstring_view path)
{
    std::wstring out = NormalizeSlashes(path);
    while (out.size() > 3 && out.back() == L'\\')
        out.pop_back();
    return FoldCase(out);
}

std::wstring KnownRecentDir()
{
    PWSTR raw = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_Recent, KF_FLAG_DEFAULT, nullptr, &raw)) || !raw)
        return {};
    std::wstring dir(raw);
    CoTaskMemFree(raw);
    if (!dir.empty() && dir.back() != L'\\')
        dir.push_back(L'\\');
    return dir;
}

std::wstring ShellItemPath(IShellItem* item)
{
    if (!item)
        return {};
    PWSTR raw = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &raw)) || !raw) {
        if (FAILED(item->GetDisplayName(SIGDN_DESKTOPABSOLUTEEDITING, &raw)) || !raw)
            return {};
    }
    std::wstring out(raw);
    CoTaskMemFree(raw);
    return out;
}

int64_t ShellItemTimestamp(IShellItem* item, const WIN32_FILE_ATTRIBUTE_DATA& fileAttr)
{
    winrt::com_ptr<IShellItem2> item2;
    if (item && SUCCEEDED(item->QueryInterface(IID_PPV_ARGS(item2.put()))) && item2) {
        FILETIME ft{};
        if (SUCCEEDED(item2->GetFileTime(PKEY_DateAccessed, &ft))) {
            if (const int64_t t = FileTimeToInt64(ft); t > 0)
                return t;
        }
        if (SUCCEEDED(item2->GetFileTime(PKEY_DateModified, &ft))) {
            if (const int64_t t = FileTimeToInt64(ft); t > 0)
                return t;
        }
    }
    return FileTimeToInt64(fileAttr.ftLastWriteTime);
}

std::wstring ResolveShortcutTarget(IShellLinkW* link, IPersistFile* persist, const std::wstring& lnkPath)
{
    if (!link || !persist || FAILED(persist->Load(lnkPath.c_str(), STGM_READ)))
        return {};
    std::array<wchar_t, MAX_PATH * 4> target{};
    if (FAILED(link->GetPath(target.data(), static_cast<int>(target.size()), nullptr, SLGP_RAWPATH)))
        return {};
    return target.data();
}

std::optional<DWORD> ReadRegDword(HKEY root, const wchar_t* subKey, const wchar_t* valueName)
{
    DWORD value = 0;
    DWORD size = sizeof(value);
    if (RegGetValueW(root, subKey, valueName, RRF_RT_REG_DWORD, nullptr, &value, &size) == ERROR_SUCCESS)
        return value;
    return std::nullopt;
}

bool LoadFromShellHome(size_t limit, std::vector<Entry>& out)
{
    winrt::com_ptr<IShellItem> home;
    if (FAILED(SHCreateItemFromParsingName(kHomeNamespace, nullptr, IID_PPV_ARGS(home.put()))) || !home)
        return false;

    winrt::com_ptr<IEnumShellItems> enumerator;
    if (FAILED(home->BindToHandler(nullptr, BHID_EnumItems, IID_PPV_ARGS(enumerator.put()))) || !enumerator)
        return false;

    std::unordered_set<std::wstring> seen;
    while (out.size() < limit) {
        winrt::com_ptr<IShellItem> item;
        ULONG fetched = 0;
        if (enumerator->Next(1, item.put(), &fetched) != S_OK || !item)
            break;

        SFGAOF sfgao = 0;
        if (SUCCEEDED(item->GetAttributes(SFGAO_FOLDER | SFGAO_STREAM, &sfgao)) && (sfgao & SFGAO_FOLDER) != 0 && (sfgao & SFGAO_STREAM) == 0)
            continue;

        std::wstring target = ShellItemPath(item.get());
        if (!IsLocalDriveFilePath(target))
            continue;

        WIN32_FILE_ATTRIBUTE_DATA fa{};
        if (!GetFileAttributesExW(target.c_str(), GetFileExInfoStandard, &fa) || (fa.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
            continue;

        if (!seen.insert(NormalizeCompareKey(target)).second)
            continue;

        auto [name, folder] = SplitFileNameAndFolder(target);
        if (name.empty())
            continue;

        const int64_t timestamp = ShellItemTimestamp(item.get(), fa);
        out.push_back({std::move(target), std::move(name), std::move(folder), timestamp});
    }
    return true;
}

std::vector<Entry> LoadFromRecentFolder(size_t limit)
{
    const std::wstring dir = KnownRecentDir();
    if (dir.empty())
        return {};

    std::vector<LinkFile> links;
    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileW((dir + L"*.lnk").c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE)
        return {};
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
            continue;
        links.push_back({dir + fd.cFileName, FileTimeToInt64(fd.ftLastWriteTime)});
    } while (FindNextFileW(find, &fd) != FALSE);
    FindClose(find);

    if (links.empty())
        return {};

    std::ranges::stable_sort(links, [](const LinkFile& a, const LinkFile& b) { return a.modified > b.modified; });

    winrt::com_ptr<IShellLinkW> link;
    winrt::com_ptr<IPersistFile> persist;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(link.put()))) ||
        FAILED(link->QueryInterface(IID_PPV_ARGS(persist.put()))))
        return {};

    std::vector<Entry> candidates;
    candidates.reserve(std::min(limit, links.size()));
    std::unordered_set<std::wstring> seen;
    for (const LinkFile& lf : links) {
        if (candidates.size() >= limit)
            break;
        std::wstring target = ResolveShortcutTarget(link.get(), persist.get(), lf.fullPath);
        if (!IsLocalDriveFilePath(target))
            continue;
        const DWORD attrs = GetFileAttributesW(target.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0)
            continue;
        if (!seen.insert(NormalizeCompareKey(target)).second)
            continue;
        auto [name, folder] = SplitFileNameAndFolder(target);
        if (name.empty())
            continue;
        candidates.push_back({std::move(target), std::move(name), std::move(folder), lf.modified});
    }
    return OrderAndDedupeFallbackEntries(std::move(candidates), limit);
}

bool InvokeHomeRemoveVerb(IShellItem* item)
{
    winrt::com_ptr<IContextMenu> contextMenu;
    if (!item || FAILED(item->BindToHandler(nullptr, BHID_SFUIObject, IID_PPV_ARGS(contextMenu.put()))) || !contextMenu)
        return false;

    const ScopedMenu menu;
    if (!menu.handle || FAILED(contextMenu->QueryContextMenu(menu.handle, 0, 1, 0x7FFF, CMF_OPTIMIZEFORINVOKE)))
        return false;

    // Matches Files' WindowsRecentItemsService: try file removal and Quick Access / Home verbs.
    static constexpr std::array<const char*, 3> kVerbs{"remove", "removefromhome", "unpinfromhome"};
    for (const char* verb : kVerbs) {
        CMINVOKECOMMANDINFO cmi{};
        cmi.cbSize = sizeof(cmi);
        cmi.fMask = CMIC_MASK_FLAG_NO_UI;
        cmi.lpVerb = verb;
        cmi.nShow = SW_HIDE;
        if (SUCCEEDED(contextMenu->InvokeCommand(&cmi)))
            return true;
    }
    return false;
}

bool RemoveFromRecentFolderFallback(const std::wstring& targetKey)
{
    const std::wstring dir = KnownRecentDir();
    if (dir.empty())
        return false;

    winrt::com_ptr<IShellLinkW> link;
    winrt::com_ptr<IPersistFile> persist;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(link.put()))) ||
        FAILED(link->QueryInterface(IID_PPV_ARGS(persist.put()))))
        return false;

    bool removed = false;
    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileW((dir + L"*.lnk").c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE)
        return false;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
            continue;
        const std::wstring lnkPath = dir + fd.cFileName;
        const std::wstring resolved = ResolveShortcutTarget(link.get(), persist.get(), lnkPath);
        if (!resolved.empty() && NormalizeCompareKey(resolved) == targetKey) {
            if (DeleteFileW(lnkPath.c_str()) != FALSE)
                removed = true;
        }
    } while (FindNextFileW(find, &fd) != FALSE);
    FindClose(find);
    return removed;
}

} // namespace

std::pair<std::wstring, std::wstring> SplitFileNameAndFolder(std::wstring_view path)
{
    const size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring_view::npos)
        return {std::wstring(path), {}};
    std::wstring name(path.substr(slash + 1));
    std::wstring folder(path.substr(0, slash == 2 && path[1] == L':' ? 3 : slash));
    return {std::move(name), std::move(folder)};
}

bool IsLocalDriveFilePath(std::wstring_view path)
{
    return path.size() >= 4 && std::iswalpha(static_cast<wint_t>(path[0])) != 0 && path[1] == L':' && (path[2] == L'\\' || path[2] == L'/');
}

bool IsRecentEnabled(const PolicyState& policy)
{
    if (policy.hklmNoRecentDocsHistory && *policy.hklmNoRecentDocsHistory != 0)
        return false;
    if (policy.hkcuNoRecentDocsHistory && *policy.hkcuNoRecentDocsHistory != 0)
        return false;
    if (policy.startTrackDocs && *policy.startTrackDocs == 0)
        return false;
    return true;
}

std::vector<Entry> OrderAndDedupeFallbackEntries(std::vector<Entry> candidates, size_t maxItems)
{
    if (maxItems == 0 || candidates.empty())
        return {};
    std::ranges::stable_sort(candidates, [](const Entry& a, const Entry& b) { return a.modifiedFileTime > b.modifiedFileTime; });

    std::vector<Entry> out;
    out.reserve(std::min(maxItems, candidates.size()));
    std::unordered_set<std::wstring> seen;
    for (Entry& candidate : candidates) {
        if (out.size() >= maxItems)
            break;
        if (candidate.path.empty())
            continue;
        if (!seen.insert(NormalizeCompareKey(candidate.path)).second)
            continue;
        if (candidate.name.empty()) {
            auto [name, folder] = SplitFileNameAndFolder(candidate.path);
            if (name.empty())
                continue;
            candidate.name = std::move(name);
            if (candidate.folder.empty())
                candidate.folder = std::move(folder);
        }
        out.push_back(std::move(candidate));
    }
    return out;
}

LoadResult Load(size_t limit)
{
    LoadResult result;
    if (limit == 0)
        return result;

    const StaComScope com;
    if (LoadFromShellHome(limit, result.entries)) {
        // Home lists only the latest twenty or so; the Recent folder fills the rest, newest first.
        result.source = Source::ShellHome;
        std::unordered_set<std::wstring> seen;
        for (const Entry& e : result.entries)
            seen.insert(NormalizeCompareKey(e.path));
        for (Entry& e : LoadFromRecentFolder(limit)) {
            if (result.entries.size() >= limit)
                break;
            if (seen.insert(NormalizeCompareKey(e.path)).second)
                result.entries.push_back(std::move(e));
        }
        return result;
    }

    result.source = Source::RecentFolder;
    result.entries = LoadFromRecentFolder(limit);
    return result;
}

std::vector<Entry> LoadRecentFiles(size_t maxItems) { return Load(maxItems).entries; }

bool Enabled()
{
    PolicyState policy;
    policy.startTrackDocs = ReadRegDword(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced", L"Start_TrackDocs");
    policy.hkcuNoRecentDocsHistory =
        ReadRegDword(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Policies\\Explorer", L"NoRecentDocsHistory");
    policy.hklmNoRecentDocsHistory =
        ReadRegDword(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Policies\\Explorer", L"NoRecentDocsHistory");
    return IsRecentEnabled(policy);
}

bool Add(std::wstring_view path)
{
    if (path.empty())
        return false;
    const std::wstring normalized = NormalizeSlashes(path);
    SHAddToRecentDocs(SHARD_PATHW, normalized.c_str());
    return true;
}

bool Remove(std::wstring_view path)
{
    if (path.empty())
        return false;
    const std::wstring targetKey = NormalizeCompareKey(path);
    if (targetKey.empty())
        return false;

    const StaComScope com;
    winrt::com_ptr<IShellItem> home;
    winrt::com_ptr<IEnumShellItems> enumerator;
    if (SUCCEEDED(SHCreateItemFromParsingName(kHomeNamespace, nullptr, IID_PPV_ARGS(home.put()))) && home &&
        SUCCEEDED(home->BindToHandler(nullptr, BHID_EnumItems, IID_PPV_ARGS(enumerator.put()))) && enumerator) {
        for (;;) {
            winrt::com_ptr<IShellItem> item;
            ULONG fetched = 0;
            if (enumerator->Next(1, item.put(), &fetched) != S_OK || !item)
                break;

            SFGAOF sfgao = 0;
            if (SUCCEEDED(item->GetAttributes(SFGAO_FOLDER | SFGAO_STREAM, &sfgao)) && (sfgao & SFGAO_FOLDER) != 0 && (sfgao & SFGAO_STREAM) == 0)
                continue;

            const std::wstring itemPath = ShellItemPath(item.get());
            if (!itemPath.empty() && NormalizeCompareKey(itemPath) == targetKey) {
                InvokeHomeRemoveVerb(item.get());
                break;
            }
        }
    }
    // Its shortcut in the Recent folder goes too, or the list would bring it back from there.
    return RemoveFromRecentFolderFallback(targetKey);
}

bool Clear()
{
    const StaComScope com;
    SHAddToRecentDocs(SHARD_PIDL, nullptr);
    return true;
}

struct Watcher::Impl {
    HWND notify = nullptr;
    UINT msg = 0;
    std::wstring dirOverride;
    winrt::handle stopEvent;
    std::atomic<bool> stop{false};
    std::thread thread;

    Impl(HWND hwnd, UINT message, std::wstring overrideDir)
        : notify(hwnd),
          msg(message),
          dirOverride(std::move(overrideDir)),
          stopEvent(CreateEventW(nullptr, TRUE, FALSE, nullptr))
    {
        if (stopEvent)
            thread = std::thread([this] { Run(); });
    }

    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;
    ~Impl()
    {
        stop.store(true, std::memory_order_release);
        if (stopEvent)
            SetEvent(stopEvent.get());
        if (thread.joinable())
            thread.join();
    }

    void Run() const
    {
        const StaComScope com;
        std::wstring dir = dirOverride.empty() ? KnownRecentDir() : dirOverride;
        while (dir.size() > 3 && (dir.back() == L'\\' || dir.back() == L'/'))
            dir.pop_back();
        if (dir.empty())
            return;

        HANDLE dirWatch = FindFirstChangeNotificationW(dir.c_str(), TRUE, kWatchFilter);
        if (dirWatch == INVALID_HANDLE_VALUE) {
            Log(L"recent: FindFirstChangeNotificationW failed for %s (%lu)", dir.c_str(), GetLastError());
            WaitForSingleObject(stopEvent.get(), INFINITE);
            return;
        }

        auto drainWatch = [&] {
            while (dirWatch != INVALID_HANDLE_VALUE && WaitForSingleObject(dirWatch, 0) == WAIT_OBJECT_0) {
                if (FindNextChangeNotification(dirWatch) == FALSE) {
                    FindCloseChangeNotification(dirWatch);
                    dirWatch = INVALID_HANDLE_VALUE;
                    break;
                }
            }
        };

        while (!stop.load(std::memory_order_acquire) && dirWatch != INVALID_HANDLE_VALUE) {
            const std::array<HANDLE, 2> waits{stopEvent.get(), dirWatch};
            const DWORD hit = WaitForMultipleObjects(static_cast<DWORD>(waits.size()), waits.data(), FALSE, INFINITE);
            if (hit == WAIT_OBJECT_0 || hit == WAIT_FAILED || stop.load(std::memory_order_acquire))
                break;

            drainWatch();
            if (WaitForSingleObject(stopEvent.get(), kWatchSettleMs) == WAIT_OBJECT_0 || stop.load(std::memory_order_acquire))
                break;
            drainWatch();

            if (notify && !stop.load(std::memory_order_acquire))
                PostMessageW(notify, msg, 0, 0);
        }

        if (dirWatch != INVALID_HANDLE_VALUE)
            FindCloseChangeNotification(dirWatch);
    }
};

Watcher::Watcher(HWND notify, UINT msg, std::wstring watchDirOverride) : impl_(std::make_unique<Impl>(notify, msg, std::move(watchDirOverride))) {}

Watcher::~Watcher() = default;

} // namespace atrium::recent
