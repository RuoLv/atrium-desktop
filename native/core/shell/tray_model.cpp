// Pipeline and evidence contracts: docs/TRAY.md. All shell/UIA work stays on Worker.
#include "shell/tray_model.h"

#include "log.h"
#include "shell/messengers.h"
#include "shell/shell_icon.h"
#include "shell/shell_taskbar.h"
#include "shell/task_model.h"
#include "shell/tray_host_wire.h"
#include "shell/tray_image.h"
#include "shell/tray_match.h"
#include "win32_path.h"

#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <tlhelp32.h>
#include <uiautomation.h>
#include <wincodec.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <map>
#include <set>

namespace atrium {

namespace {

constexpr int kIconPx = 64;
constexpr size_t kMaxHostNames = 256;
using InkCache = std::map<uint64_t, std::pair<std::shared_ptr<const IconImage>, bool>>;
using HostNameMap = std::map<std::wstring, std::pair<std::wstring, std::wstring>>;

std::wstring VersionString(const std::wstring& path, const wchar_t* field)
{
    DWORD handle = 0, size = GetFileVersionInfoSizeW(path.c_str(), &handle);
    std::vector<BYTE> data(size);
    if (!size || !GetFileVersionInfoW(path.c_str(), 0, size, data.data()))
        return {};
    WORD* lang = nullptr;
    UINT len = 0;
    wchar_t block[16]{};
    if (VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&lang), &len) && len >= 4)
        swprintf_s(block, L"%04x%04x", lang[0], lang[1]);
    for (const wchar_t* cp : {block[0] ? static_cast<const wchar_t*>(block) : L"040904B0", L"040904B0", L"040904E4"}) {
        wchar_t sub[96];
        swprintf_s(sub, L"\\StringFileInfo\\%s\\%s", cp, field);
        wchar_t* value = nullptr;
        if (VerQueryValueW(data.data(), sub, reinterpret_cast<void**>(&value), &len) && value && len && *value)
            return value;
    }
    return {};
}

// "{6D809377-...}\Tailscale\tailscale-ipn.exe": a known folder, then the rest.
std::wstring ResolveKnownFolder(const std::wstring& path)
{
    GUID id{};
    PWSTR base = nullptr;
    if (path.size() < 39 || path[0] != L'{' || FAILED(CLSIDFromString(path.substr(0, 38).c_str(), &id)))
        return path;
    std::wstring out = SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_DEFAULT, nullptr, &base)) ? std::wstring(base) + path.substr(38) : path;
    return CoTaskMemFree(base), out;
}

std::vector<tray_detail::Record> ReadRecords(bool& ordered)
{
    std::vector<tray_detail::Record> out;
    ordered = false;
    HKEY root = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Control Panel\\NotifyIconSettings", 0, KEY_READ, &root) != ERROR_SUCCESS)
        return out;
    std::map<unsigned long long, size_t> order;
    DWORD bytes = 0;
    if (RegGetValueW(root, nullptr, L"UIOrderList", RRF_RT_REG_BINARY, nullptr, nullptr, &bytes) == ERROR_SUCCESS && bytes >= 8 && bytes < (1u << 16)) {
        std::vector<unsigned long long> ids(bytes / 8);
        DWORD got = DWORD(ids.size() * 8);
        if (RegGetValueW(root, nullptr, L"UIOrderList", RRF_RT_REG_BINARY, nullptr, ids.data(), &got) == ERROR_SUCCESS)
            for (size_t i = 0; i < ids.size(); ++i)
                order.try_emplace(ids[i], i);
    }
    ordered = !order.empty();
    auto readStr = [&](const wchar_t* sub, const wchar_t* val, wchar_t* buf, DWORD cap) {
        return RegGetValueW(root, sub, val, RRF_RT_REG_SZ, nullptr, buf, &cap) == ERROR_SUCCESS;
    };
    auto readDword = [&](const wchar_t* sub, const wchar_t* val, DWORD& outVal) {
        DWORD sz = sizeof(outVal);
        return RegGetValueW(root, sub, val, RRF_RT_REG_DWORD, nullptr, &outVal, &sz) == ERROR_SUCCESS;
    };
    for (DWORD i = 0;; ++i) {
        wchar_t name[128], buf[1024];
        DWORD len = 128, size = 0, uid = 0, promoted = 0;
        if (RegEnumKeyExW(root, i, name, &len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS)
            break;
        tray_detail::Record r;
        r.id = name;
        if (readStr(name, L"ExecutablePath", buf, sizeof(buf)))
            r.exe = FoldCase(ResolveKnownFolder(buf)), r.packageFamily = ExtractPackageFamilyName(r.exe);
        if (readStr(name, L"InitialTooltip", buf, sizeof(buf)))
            r.tip = tray::RepairMojibakeTip(buf);
        if (RegGetValueW(root, name, L"IconSnapshot", RRF_RT_REG_BINARY, nullptr, nullptr, &size) == ERROR_SUCCESS && size && size < (1u << 20)) {
            r.png.resize(size);
            if (RegGetValueW(root, name, L"IconSnapshot", RRF_RT_REG_BINARY, nullptr, r.png.data(), &size) != ERROR_SUCCESS || size > r.png.size())
                r.png.clear();
            else
                r.png.resize(size);
        }
        if (readDword(name, L"UID", uid))
            r.hasUid = true, r.uid = uid;
        if (readStr(name, L"IconGuid", buf, sizeof(buf)))
            CLSIDFromString(buf, &r.guid);
        if (readDword(name, L"IsPromoted", promoted))
            r.promoted = promoted != 0;
        if (auto it = order.find(wcstoull(name, nullptr, 10)); it != order.end())
            r.order = it->second;
        if (!r.exe.empty())
            out.push_back(std::move(r));
    }
    return RegCloseKey(root), out;
}

struct Program {
    std::vector<std::wstring> titles;
    std::vector<HWND> windows;
    std::wstring packageFamily;
};

std::map<std::wstring, Program> RunningPrograms()
{
    std::map<DWORD, std::wstring> paths;
    std::map<std::wstring, Program> out;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W pe{sizeof(pe)};
    if (snap != INVALID_HANDLE_VALUE) {
        for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
            std::wstring procPath = L"|" + FoldCase(pe.szExeFile), procFamily;
            if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID)) {
                if (const std::wstring img = ProcessImagePath(p); !img.empty())
                    procPath = FoldCase(img), procFamily = ExtractPackageFamilyName(procPath);
                if (procFamily.empty())
                    procFamily = ExtractPackageFamilyName(ProcessAumid(p));
                CloseHandle(p);
            }
            paths[pe.th32ProcessID] = procPath;
            Program& prog = out[procPath];
            if (prog.packageFamily.empty() && !procFamily.empty())
                prog.packageFamily = std::move(procFamily);
        }
        CloseHandle(snap);
    }
    struct Ctx {
        std::map<DWORD, std::wstring>* paths;
        std::map<std::wstring, Program>* out;
        bool titles;
    } ctx{&paths, &out, true};
    auto each = [](HWND h, LPARAM l) -> BOOL {
        auto* c = reinterpret_cast<Ctx*>(l);
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        auto it = c->paths->find(pid);
        if (it == c->paths->end())
            return TRUE;
        Program& p = (*c->out)[it->second];
        p.windows.push_back(h);
        wchar_t title[256];
        if (c->titles && IsWindowVisible(h) && InternalGetWindowText(h, title, 256) > 0)
            p.titles.emplace_back(title);
        return TRUE;
    };
    EnumWindows(each, reinterpret_cast<LPARAM>(&ctx));
    ctx.titles = false;
    for (HWND h = FindWindowExW(HWND_MESSAGE, nullptr, nullptr, nullptr); h; h = FindWindowExW(HWND_MESSAGE, h, nullptr, nullptr))
        each(h, reinterpret_cast<LPARAM>(&ctx));
    return out;
}

bool QueryExplorerIconRect(HWND h, UINT uid, const GUID* guid, RECT& rect, ShellProbe& probe)
{
    const ULONGLONG now = GetTickCount64();
    const bool reprobe = now - probe.lastProbeMs >= 500;
    if (!probe.responsive || !probe.shell || IsHungAppWindow(probe.shell) || (reprobe && !ShellResponsive(probe.shell, 500))) {
        probe.responsive = false;
        return false;
    }
    if (reprobe)
        probe.lastProbeMs = now;
    bool timedOut = false;
    if (tray_wire::QueryShellIconRect(probe.shell, h, uid, guid, rect, 500, &timedOut))
        return true;
    if (timedOut || IsHungAppWindow(probe.shell))
        probe.responsive = false;
    return false;
}

bool HasIcon(const std::vector<HWND>& windows, UINT uid, RECT& bounds, std::wstring& identity, ShellProbe& probe, std::set<std::pair<HWND, UINT>>& claimed)
{
    for (HWND h : windows) {
        if (!probe.responsive)
            return false;
        RECT r{};
        if (claimed.contains({h, uid}) || !QueryExplorerIconRect(h, uid, nullptr, r, probe))
            continue;
        bounds = r;
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        identity = L"uid:" + std::to_wstring(pid) + L":" + std::to_wstring(reinterpret_cast<uintptr_t>(h)) + L":" + std::to_wstring(uid);
        return claimed.emplace(h, uid), true;
    }
    return false;
}

const Program* ProbeLiveIcon(const tray_detail::Record& record, const std::map<std::wstring, Program>& running, RECT& bounds, std::wstring& identity,
                             ShellProbe& probe, std::set<std::pair<HWND, UINT>>& claimed)
{
    static const Program kEmpty;
    const auto exact = running.find(record.exe);
    const Program& primary = exact == running.end() ? kEmpty : exact->second;
    if (record.guid != GUID_NULL) {
        wchar_t guid[40]{};
        if (!QueryExplorerIconRect(nullptr, 0, &record.guid, bounds, probe) || !StringFromGUID2(record.guid, guid, 40))
            return nullptr;
        return (identity = L"guid:" + std::wstring(guid)), &primary;
    }
    if (!record.hasUid)
        return nullptr;
    if (HasIcon(primary.windows, record.uid, bounds, identity, probe, claimed))
        return &primary;
    const auto elevated = running.find(L"|" + FoldCase(PathFindFileNameW(record.exe.c_str())));
    const bool present = elevated != running.end() && (GetFileAttributesW(record.exe.c_str()) != INVALID_FILE_ATTRIBUTES ||
                                                       (GetLastError() != ERROR_FILE_NOT_FOUND && GetLastError() != ERROR_PATH_NOT_FOUND));
    return present && HasIcon(elevated->second.windows, record.uid, bounds, identity, probe, claimed) ? &elevated->second : nullptr;
}

std::wstring GuidString(const GUID& guid)
{
    wchar_t buf[40]{};
    return guid != GUID_NULL && StringFromGUID2(guid, buf, 40) ? buf : std::wstring{};
}

std::pair<std::wstring, std::wstring> ExeVersionNames(const std::wstring& path, HostNameMap& cache)
{
    if (path.empty() || tray::IsShellExplorerExe(path))
        return {};
    constexpr size_t kMaxVersionCache = 256;
    if (cache.size() >= kMaxVersionCache)
        cache.clear();
    auto [it, fresh] = cache.try_emplace(path);
    if (fresh)
        it->second = {VersionString(path, L"FileDescription"), VersionString(path, L"ProductName")};
    return it->second;
}

void FillRecordNames(const std::wstring& path, const Program& program, const std::wstring& tip, const std::wstring& guidOrId,
                     const std::map<std::wstring, std::vector<std::wstring>>& labels, HostNameMap& version, std::vector<std::wstring>& out, size_t& firstTitle)
{
    if (tray::IsShellExplorerExe(path)) {
        out = {tip};
        if (const auto known = tray::KnownShellTray(guidOrId))
            out.insert(out.end(), known->aliases.begin(), known->aliases.end());
        firstTitle = out.size();
        return;
    }
    auto [desc, prod] = ExeVersionNames(path, version);
    std::wstring stem = PathFindFileNameW(path.c_str());
    if (auto dot = stem.rfind(L'.'); dot != std::wstring::npos)
        stem.resize(dot);
    out = {tip, std::move(desc), std::move(prod), stem};
    if (const auto known = tray::KnownShellTray(guidOrId))
        out.insert(out.end(), known->aliases.begin(), known->aliases.end());
    if (auto it = labels.find(path); it != labels.end())
        out.insert(out.end(), it->second.begin(), it->second.end());
    firstTitle = out.size();
    out.insert(out.end(), program.titles.begin(), program.titles.end());
}

struct Picture {
    uint64_t version = 0;
    std::wstring exe;
    std::vector<BYTE> snapshot;
    std::shared_ptr<const IconImage> image, inked;
    bool inkedOnLight = false, allowAppIcon = false;
};

bool ResolveRecordAppIcon(const tray_detail::Record& r, const std::wstring& recordId, IconImage& img)
{
    if (tray::IsShellExplorerExe(r.exe)) {
        const auto known = tray::KnownShellTray(recordId.empty() ? GuidString(r.guid) : recordId);
        return known && known->iconDll && LoadShellImage(known->iconDll, kIconPx, img);
    }
    if (LoadAtriumIcon(r.exe, kIconPx, img))
        return true;
    if (!r.packageFamily.empty() || detail::IsPackagedPath(r.exe))
        if (const std::wstring aumid = detail::PackagedAumidForExe(r.exe); !aumid.empty() && LoadShellImage(detail::AppsFolderPath(aumid), kIconPx, img))
            return true;
    return LoadShellImage(r.exe, kIconPx, img);
}

void ResolveRecordPicture(const tray_detail::Record& r, const std::wstring& recordId, Picture& pic, uint64_t& nextImageVersion, bool allowAppIconResolve)
{
    if (pic.version && pic.exe == r.exe && pic.snapshot == r.png && pic.allowAppIcon == allowAppIconResolve)
        return;
    IconImage img;
    const auto art = tray_detail::ResolveRecordArtworkForPrivilege(
        allowAppIconResolve, [&] { return tray_detail::DecodeIconSnapshotPng(r.png, img); }, [&] { return ResolveRecordAppIcon(r, recordId, img); },
        [&] { return !tray::IsShellExplorerExe(r.exe) && LoadEmbeddedExeIconSafe(r.exe, kIconPx, img); });
    if (art == tray::Artwork::Missing)
        img = {};
    pic.version = ++nextImageVersion, pic.exe = r.exe, pic.snapshot = r.png, pic.allowAppIcon = allowAppIconResolve;
    const wchar_t* const logId = recordId.empty() ? r.id.c_str() : recordId.c_str();
    Log(L"tray: artwork identity=%s source=%s version=%llu bytes=%zu allowApp=%d", logId,
        art == tray::Artwork::Snapshot    ? L"snapshot" :
        art == tray::Artwork::Application ? L"application" :
                                            L"missing",
        pic.version, r.png.size(), allowAppIconResolve ? 1 : 0);
    std::tie(pic.inked, pic.inkedOnLight) = tray_detail::MakeInked(img);
    if (pic.inked)
        Log(L"tray: %s draws a %s glyph: it follows the ink", PathFindFileNameW(r.exe.c_str()), pic.inkedOnLight ? L"white" : L"black");
    pic.image = img.Empty() ? nullptr : std::make_shared<const IconImage>(std::move(img));
}

std::map<std::wstring, size_t> BuildWindowsOrder(const std::vector<tray_detail::Record>& records)
{
    std::map<std::wstring, size_t> out;
    for (const tray_detail::Record& r : records) {
        if (r.order == SIZE_MAX)
            continue;
        if (const std::wstring guid = GuidString(r.guid); !guid.empty())
            out.try_emplace(L"guid:" + guid, r.order);
        if (r.hasUid)
            out.try_emplace(L"uid:" + r.exe + L"|" + std::to_wstring(r.uid), r.order);
        if (auto [it, fresh] = out.try_emplace(L"exe:" + r.exe, r.order); !fresh)
            it->second = std::min(it->second, r.order);
    }
    return out;
}

void LogTrayRefresh(bool changed, size_t iconCount, int recognised, bool ordered, const std::vector<tray_detail::Found>& buttons,
                    const std::vector<tray_detail::Record>& records, const std::vector<int>& match, ULONGLONG elapsedMs, ULONGLONG readMs, bool available)
{
    const bool classic = std::ranges::any_of(buttons, [](const tray_detail::Found& f) { return f.toolbar != nullptr; });
    if (changed) {
        Log(L"tray: %zu icons (%d recognised %s%s) in %llu ms%s", iconCount, recognised, ordered ? L"in Windows' order" : L"by name",
            classic ? L", classic tray" : L"", elapsedMs, available ? L"" : L", the shell's tray was not found");
        for (size_t b = 0; b < buttons.size(); ++b)
            Log(L"tray: item=%zu source=%s match=%s promoted=%d index=%d identity=%s tip='%s' exe='%s'", b, buttons[b].element ? L"uia" : L"record",
                tray::MethodName(buttons[b].method), buttons[b].promoted, buttons[b].index, buttons[b].recordId.c_str(), tray::Title(buttons[b].tip).c_str(),
                match[b] >= 0 ? records[size_t(match[b])].exe.c_str() : L"-");
    } else if (elapsedMs > 500)
        Log(L"tray: slow unchanged refresh totalMs=%llu uiaMs=%llu", elapsedMs, readMs);
}

bool TrayOwnerIsLive(HWND window, DWORD pid)
{
    DWORD owner = 0;
    return GetWindowThreadProcessId(window, &owner) != 0 && (!pid || owner == pid);
}

bool ExplorerRecordIsLive(const TrayIcon& icon)
{
    uint32_t pid = 0;
    uint64_t hwnd = 0, uid = 0;
    if (!tray::ParseExplorerRecordId(icon.recordId, pid, hwnd, uid) || !hwnd)
        return true;
    return TrayOwnerIsLive(reinterpret_cast<HWND>(static_cast<uintptr_t>(hwnd)), pid);
}

bool ExplorerRecordMatchesHosted(const TrayIcon& icon, const HostIcon& gone)
{
    if (gone.key.starts_with(L"guid:"))
        return icon.recordId == gone.key;
    uint32_t pid = 0;
    uint64_t hwnd = 0, uid = 0;
    if (!tray::ParseExplorerRecordId(icon.recordId, pid, hwnd, uid))
        return false;
    if (gone.hwnd && hwnd == static_cast<uint64_t>(reinterpret_cast<uintptr_t>(gone.hwnd)) && uid == gone.uid)
        return true;
    return gone.pid != 0 && pid == gone.pid && !gone.exe.empty() && icon.exe == gone.exe;
}

std::vector<TrayIcon> MergeSnapshotIcons(const std::vector<TrayIcon>& explorer, std::vector<HostIcon>& hosted, const std::map<std::wstring, size_t>& order,
                                         const HostNameMap& names, std::vector<std::wstring>& missingMetaExes, InkCache& ink, InkCache& newInk)
{
    std::erase_if(hosted, [](const HostIcon& h) { return h.hidden; });
    std::vector<tray::HostedEntry> hostEntries;
    hostEntries.reserve(hosted.size());
    for (const auto& h : hosted) {
        std::wstring desc, prod;
        if (!h.exe.empty() && !tray::IsShellExplorerExe(h.exe)) {
            if (auto it = names.find(h.exe); it != names.end())
                desc = it->second.first, prod = it->second.second;
            else if (std::ranges::find(missingMetaExes, h.exe) == missingMetaExes.end())
                missingMetaExes.push_back(h.exe);
            if (desc.empty())
                desc = prod.empty() ? PathFindFileNameW(h.exe.c_str()) : prod;
        }
        hostEntries.push_back({h.key, h.exe, tray::RepairMojibakeTip(h.tip), std::move(desc), std::move(prod), h.uid, h.uid != 0 || h.key.starts_with(L"hwnd:"),
                               uint32_t(h.pid)});
    }
    std::vector<tray::ExplorerEntry> expEntries;
    expEntries.reserve(explorer.size());
    for (const auto& e : explorer)
        expEntries.push_back({e.recordId, e.exe, e.tip, e.image != nullptr});
    const auto merged = tray::MergeHostedIcons(hostEntries, expEntries);
    const ULONGLONG now = GetTickCount64();
    std::vector<TrayIcon> next;
    next.reserve(hosted.size() + merged.extraExplorer.size());
    for (size_t i = 0; i < hosted.size(); ++i) {
        const TrayIcon* displayFb = merged.hostedFallback[i] != tray::kNone ? &explorer[merged.hostedFallback[i]] : nullptr;
        const TrayIcon* targetFb = merged.hostedTarget[i] != tray::kNone ? &explorer[merged.hostedTarget[i]] : nullptr;
        next.push_back(tray_detail::BuildHostedIcon(hosted[i], hostEntries[i], displayFb, targetFb, order, ink, newInk, now));
    }
    for (size_t ei : merged.extraExplorer)
        next.push_back(explorer[ei]);
    return tray_detail::InWindowsOrder(std::move(next));
}

} // namespace

namespace tray_detail {

bool CanOpenExistingIcon(const TrayIcon& icon)
{
    if (!icon.hostKey.empty())
        return !icon.hostWindow || TrayOwnerIsLive(icon.hostWindow, icon.pid);
    if (!ExplorerRecordIsLive(icon))
        return false;
    // A packaged app can be activated directly from its pin. Don't reveal Explorer's
    // overflow for a record without a button. Chat clients need their account-specific callback.
    return !icon.fromRecord || icon.packageFamily.empty() || MessengerOfProgram(icon.exe) != Messenger::None;
}

namespace {

void CollectExtraMultiInstanceRecords(const Record& r, const tray::Record& value, const std::map<std::wstring, Program>& running,
                                      const std::map<std::wstring, std::vector<std::wstring>>& labels, HostNameMap& version, ShellProbe& probe,
                                      std::set<std::pair<HWND, UINT>>& claimed, std::vector<Record>& extraRecords, std::vector<tray::Record>& extraRs)
{
    if (r.guid != GUID_NULL || !r.hasUid || !IsMultiInstanceMessenger(r.exe))
        return;
    std::set<DWORD> seenPids;
    if (const DWORD firstPid = tray::RecordPid(value.identity))
        seenPids.insert(firstPid);
    for (;;) {
        RECT extraBounds{};
        std::wstring extraIdentity;
        const Program* extraMatched = ProbeLiveIcon(r, running, extraBounds, extraIdentity, probe, claimed);
        if (!extraMatched)
            break;
        const DWORD extraPid = tray::RecordPid(extraIdentity);
        if (extraPid == 0 || !seenPids.insert(extraPid).second)
            continue;
        Record extraRec = r;
        extraRec.id = r.id + L"#pid:" + std::to_wstring(extraPid);
        tray::Record extraVal{
            extraRec.id, extraRec.exe,      extraRec.tip,   extraIdentity,
            true,        extraRec.promoted, extraRec.order, tray::Rect{extraBounds.left, extraBounds.top, extraBounds.right, extraBounds.bottom}};
        FillRecordNames(extraRec.exe, *extraMatched, extraRec.tip, extraRec.id, labels, version, extraVal.names, extraVal.firstTitle);
        extraRecords.push_back(std::move(extraRec));
        extraRs.push_back(std::move(extraVal));
    }
}

void AppendUnmatchedButtonPrograms(const std::vector<tray::Record>& rs, const tray::Result& initial, const std::map<std::wstring, Program>& running,
                                   const std::map<std::wstring, std::vector<std::wstring>>& labels, HostNameMap& version, std::vector<tray::Program>& ps)
{
    if (std::ranges::none_of(initial.items, [](const auto& item) { return item.button != tray::kNone && item.record == tray::kNone; }))
        return;
    for (const auto& [path, program] : running) {
        if (path.empty() || path[0] == L'|' || tray::IsShellExplorerExe(path) || program.windows.empty() || tray_detail::HasUnmatchedLive(rs, initial, path))
            continue;
        tray::Program value{path};
        FillRecordNames(path, program, {}, {}, labels, version, value.names, value.firstTitle);
        ps.push_back(std::move(value));
    }
}

} // namespace

std::vector<int> MatchButtons(std::vector<Found>& buttons, std::vector<Record>& records, bool& ordered, const std::vector<PinnedApp>& apps,
                              ReadDiagnostics* diagnostics)
{
    records = ReadRecords(ordered);
    const auto running = RunningPrograms();
    std::map<std::wstring, std::vector<std::wstring>> labels;
    for (const auto& app : apps)
        if (!app.path.empty() && !app.name.empty())
            labels[FoldCase(AppExecutable(app.path))].push_back(app.name);
    static HostNameMap version;
    auto rect = [](const RECT& r) { return tray::Rect{r.left, r.top, r.right, r.bottom}; };
    std::vector<tray::Button> bs;
    bs.reserve(buttons.size());
    for (const auto& b : buttons)
        bs.push_back({b.tip, b.promoted, rect(b.bounds)});
    std::vector<tray::Record> rs;
    ShellProbe probe;
    std::set<std::pair<HWND, UINT>> claimed;
    const size_t initialRecords = records.size();
    std::vector<Record> extraRecords;
    std::vector<tray::Record> extraRs;
    for (size_t ri = 0; ri < initialRecords; ++ri) {
        auto& r = records[ri];
        tray::Record value{r.id, r.exe, r.tip, {}, false, r.promoted, r.order};
        const std::wstring guid = GuidString(r.guid);
        if (tray::IsBuiltInShellStatusGuid(r.exe, guid.empty() ? r.id : guid)) {
            rs.push_back(std::move(value));
            continue;
        }
        RECT bounds{};
        const Program* matched = ProbeLiveIcon(r, running, bounds, value.identity, probe, claimed);
        value.live = matched != nullptr, value.bounds = rect(bounds);
        if (matched) {
            if (r.packageFamily.empty() && !matched->packageFamily.empty())
                r.packageFamily = matched->packageFamily;
            FillRecordNames(r.exe, *matched, r.tip, guid.empty() ? r.id : guid, labels, version, value.names, value.firstTitle);
            CollectExtraMultiInstanceRecords(r, value, running, labels, version, probe, claimed, extraRecords, extraRs);
        }
        rs.push_back(std::move(value));
    }
    records.insert(records.end(), std::make_move_iterator(extraRecords.begin()), std::make_move_iterator(extraRecords.end()));
    rs.insert(rs.end(), std::make_move_iterator(extraRs.begin()), std::make_move_iterator(extraRs.end()));
    std::vector<tray::Program> ps;
    const auto initial = tray::Match(bs, rs);
    AppendUnmatchedButtonPrograms(rs, initial, running, labels, version, ps);
    const auto result = tray::Match(bs, rs, ps);
    tray_detail::FillDiagnostics(rs, result, diagnostics);
    std::vector<int> match;
    for (const auto& item : result.items) {
        if (item.button == tray::kNone) {
            const auto& r = rs[item.record];
            Found f;
            f.tip = tray::FallbackRecordTip(r), f.promoted = r.promoted;
            f.index = int(std::count_if(buttons.begin(), buttons.end(), [&](const Found& b) { return b.promoted == f.promoted; }));
            buttons.push_back(std::move(f));
        }
        Found& f = buttons[match.size()];
        f.method = item.method;
        if (item.record != tray::kNone) {
            if (f.tip.empty())
                f.tip = tray::FallbackRecordTip(rs[item.record]);
            f.recordId = rs[item.record].identity, match.push_back(int(item.record));
        } else if (item.program != tray::kNone) {
            Record runRec{L"run:" + ps[item.program].exe, ps[item.program].exe};
            if (auto it = running.find(runRec.exe); it != running.end())
                runRec.packageFamily = it->second.packageFamily;
            if (runRec.packageFamily.empty())
                runRec.packageFamily = ExtractPackageFamilyName(runRec.exe);
            records.push_back(std::move(runRec)), match.push_back(int(records.size() - 1));
        } else {
            match.push_back(-1);
        }
    }
    return match;
}

bool DecodeIconSnapshotPng(const std::vector<BYTE>& bytes, IconImage& out)
{
    constexpr UINT kMaxPngInputDim = 4096;
    constexpr UINT kMaxPngDirectDim = 512;
    constexpr UINT kDownscalePngDim = 256;
    if (bytes.empty() || bytes.size() > (1u << 20))
        return false;
    winrt::com_ptr<IWICImagingFactory> wic;
    winrt::com_ptr<IWICBitmapDecoder> decoder;
    winrt::com_ptr<IWICBitmapFrameDecode> frame;
    winrt::com_ptr<IWICFormatConverter> conv;
    winrt::com_ptr<IStream> stream;
    stream.attach(SHCreateMemStream(bytes.data(), UINT(bytes.size())));
    if (!stream || FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.put()))) ||
        FAILED(wic->CreateDecoderFromStream(stream.get(), nullptr, WICDecodeMetadataCacheOnLoad, decoder.put())) || FAILED(decoder->GetFrame(0, frame.put())))
        return false;
    UINT w = 0, h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || !w || !h || w > kMaxPngInputDim || h > kMaxPngInputDim)
        return false;
    winrt::com_ptr<IWICBitmapSource> source = frame;
    if (w > kMaxPngDirectDim || h > kMaxPngDirectDim) {
        const double scale = double(kDownscalePngDim) / double((std::max)(w, h));
        const UINT outW = (std::max)(1u, UINT(std::lround(double(w) * scale)));
        const UINT outH = (std::max)(1u, UINT(std::lround(double(h) * scale)));
        winrt::com_ptr<IWICBitmapScaler> scaler;
        if (FAILED(wic->CreateBitmapScaler(scaler.put())) || FAILED(scaler->Initialize(source.get(), outW, outH, WICBitmapInterpolationModeHighQualityCubic)))
            return false;
        source = scaler;
        w = outW;
        h = outH;
    }
    if (FAILED(wic->CreateFormatConverter(conv.put())) ||
        FAILED(conv->Initialize(source.get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
        return false;
    std::vector<uint8_t> px(size_t(w) * h * 4);
    if (px.empty() || FAILED(conv->CopyPixels(nullptr, w * 4, UINT(px.size()), px.data())))
        return false;
    for (size_t i = 3; i < px.size(); i += 4) {
        if (px[i]) {
            out = IconImage::FromBgra(int(w), int(h), std::move(px));
            return true;
        }
    }
    return false;
}

} // namespace tray_detail

TrayModel::TrayModel(HWND notify, UINT msg, std::function<std::vector<PinnedApp>()> appNames)
    : notify_(notify),
      msg_(msg),
      appNames_(std::move(appNames)),
      stopEvent_(CreateEventW(nullptr, TRUE, FALSE, nullptr)),
      snapshot_(std::make_shared<const std::vector<TrayIcon>>())
{
    thread_ = std::thread([this] { Worker(); });
}

TrayModel::~TrayModel()
{
    std::unique_ptr<TrayHost> host;
    {
        std::lock_guard g(mutex_);
        stop_ = true, std::swap(host, host_);
    }
    host.reset();
    if (stopEvent_)
        SetEvent(stopEvent_);
    cv_.notify_all();
    if (thread_.joinable())
        thread_.join();
    if (stopEvent_)
        CloseHandle(stopEvent_);
}

void TrayModel::Refresh()
{
    std::lock_guard g(mutex_);
    if (std::ranges::none_of(jobs_, [](const Job& j) { return j.refresh; }))
        jobs_.push_back({true, {}});
    cv_.notify_all();
}

void TrayModel::SetHosting(bool on)
{
    std::unique_ptr<TrayHost> host;
    if (DesktopAgentClient* agent = desktopAgent_.load()) {
        agent->SetTrayHosting(on);
    } else {
        if (on == (host_ != nullptr))
            return;
        host =
            on ? std::make_unique<TrayHost>(notify_, msg_, 3000, 0, [this] { RebuildSnapshot(true), Refresh(); }, [this] { RebuildSnapshot(false); }) : nullptr;
        if (host && !host->Running())
            host.reset();
    }
    {
        std::lock_guard g(mutex_);
        std::swap(host, host_), hostInk_.clear();
    }
    host.reset(), RebuildSnapshot(true), Refresh();
}

void TrayModel::EnqueueMetaJobLocked(std::vector<std::wstring> exes)
{
    if (stop_ || exes.empty())
        return;
    if (auto existing = std::ranges::find_if(jobs_, [](const Job& j) { return j.resolveMeta; }); existing != jobs_.end()) {
        for (auto& exe : exes)
            if (existing->metaExes.size() < kMaxHostNames && std::ranges::find(existing->metaExes, exe) == existing->metaExes.end())
                existing->metaExes.push_back(std::move(exe));
    } else {
        Job job;
        job.resolveMeta = true, job.metaExes = std::move(exes);
        jobs_.push_back(std::move(job));
    }
    cv_.notify_all();
}

void TrayModel::RunMetaJob(const std::vector<std::wstring>& exes)
{
    std::vector<std::pair<std::wstring, std::pair<std::wstring, std::wstring>>> resolved;
    resolved.reserve(exes.size());
    for (const std::wstring& exe : exes) {
        if (stopEvent_ && WaitForSingleObject(stopEvent_, 0) == WAIT_OBJECT_0)
            return;
        resolved.emplace_back(exe, std::pair{VersionString(exe, L"FileDescription"), VersionString(exe, L"ProductName")});
    }
    if (resolved.empty())
        return;
    {
        std::lock_guard g(mutex_);
        if (hostNames_.size() >= kMaxHostNames)
            hostNames_.clear();
        for (auto& [exe, meta] : resolved)
            hostNames_[exe] = std::move(meta);
    }
    RebuildSnapshot(false);
}

void TrayModel::RebuildSnapshot(bool forceNotify, std::optional<bool> shellAvailable)
{
    std::lock_guard buildGuard(snapshotBuildMutex_);
    std::vector<HostIcon> hosted;
    std::vector<TrayIcon> explorer;
    std::map<std::wstring, size_t> order;
    HostNameMap names;
    InkCache ink, newInk;
    const TrayHost* hostPtr = nullptr;
    DesktopAgentClient* agent = desktopAgent_.load();
    bool hostedActive = agent && agent->Hosting() && !agent->Yielded();
    if (hostedActive) {
        hosted = agent->Icons();
        for (const auto& f : agent->FlashingIcons())
            for (HostIcon& h : hosted)
                h.flashUntil = h.key == f.hostKey ? (std::numeric_limits<ULONGLONG>::max)() : h.flashUntil;
    }
    {
        std::lock_guard g(mutex_);
        if (!agent && host_ && !host_->Yielded()) {
            hostedActive = true;
            hostPtr = host_.get(), hosted = host_->Icons();
        }
        if (hostedActive) {
            // Drop stale Explorer entries: icons gone from the host, or whose window is dead.
            for (const HostIcon& gone : lastHosted_)
                if (std::ranges::none_of(hosted, [&](const HostIcon& h) { return h.key == gone.key; }))
                    std::erase_if(icons_, [&](const TrayIcon& icon) { return ExplorerRecordMatchesHosted(icon, gone); });
            std::erase_if(icons_, [](const TrayIcon& icon) { return !ExplorerRecordIsLive(icon); });
            order = windowsOrder_, names = hostNames_, ink = hostInk_;
        }
        explorer = icons_;
    }
    if (hostedActive)
        lastHosted_ = hosted;
    else
        lastHosted_.clear();
    std::vector<std::wstring> missingMetaExes;
    std::vector<TrayIcon> next = hostedActive ? MergeSnapshotIcons(explorer, hosted, order, names, missingMetaExes, ink, newInk) : std::move(explorer);
    bool changed = false;
    {
        std::lock_guard g(mutex_);
        std::erase_if(missingMetaExes, [&](const std::wstring& exe) { return hostNames_.contains(exe); });
        if (!missingMetaExes.empty())
            EnqueueMetaJobLocked(std::move(missingMetaExes));
        if ((agent ? (desktopAgent_.load() == agent) : (host_.get() == hostPtr)) && !newInk.empty()) {
            if (hostInk_.size() > 256)
                hostInk_.clear();
            hostInk_.insert(newInk.begin(), newInk.end());
        }
        changed = !snapshot_ || next.size() != snapshot_->size() || !std::equal(next.begin(), next.end(), snapshot_->begin(), tray_detail::SameTrayIcon);
        if (changed)
            snapshot_ = std::make_shared<const std::vector<TrayIcon>>(std::move(next));
        // Loaded() must not expose the initial empty snapshot while the first scan is still merging.
        if (shellAvailable) {
            available_ = *shellAvailable;
            loaded_ = true;
        }
    }
    if ((changed || forceNotify) && notify_)
        PostMessageW(notify_, msg_, 0, 0);
}

struct TrayModel::WorkerState {
    winrt::com_ptr<IUIAutomation> uia;
    uint64_t nextImageVersion = 0;
    std::map<std::wstring, Picture> pictures;
    std::chrono::steady_clock::time_point retryAt = std::chrono::steady_clock::time_point::max();
    tray::ShellSession recoverySession;
    bool recoveryStarted = false;
    unsigned retries = 0;
};

bool TrayModel::DequeueWorkerJob(WorkerState& ws, Job& job)
{
    std::unique_lock g(mutex_);
    if (ws.retryAt == std::chrono::steady_clock::time_point::max())
        cv_.wait(g, [&] { return stop_ || !jobs_.empty(); });
    else
        cv_.wait_until(g, ws.retryAt, [&] { return stop_ || !jobs_.empty(); });
    if (stop_)
        return false;
    tray_detail::DequeueOrRecoveryRefresh(jobs_, job, ws.retryAt);
    return true;
}

void TrayModel::RunRefreshJob(WorkerState& ws, const tray::ShellSession& session, ULONGLONG findStart)
{
    bool available = false, ordered = false;
    std::vector<tray_detail::Found> buttons = tray_detail::FindButtons(ws.uia.get(), available);
    const ULONGLONG readMs = GetTickCount64() - findStart;
    const auto appNames = appNames_ ? appNames_() : std::vector<PinnedApp>{};
    std::vector<tray_detail::Record> records;
    tray_detail::ReadDiagnostics diagnostics;
    std::vector<int> match = tray_detail::MatchButtons(buttons, records, ordered, appNames, &diagnostics);
    if (session != tray_detail::ReadShellSession()) {
        Log(L"tray: discarded refresh spanning shell replacement");
        Refresh();
        return;
    }
    if (!session.Valid())
        buttons.clear(), match.clear(), available = false;
    const bool allowAppIcon = tray_detail::AllowCoreRecordAppIconResolve(desktopAgent_.load() != nullptr, CurrentPrivilegeMode());
    std::vector<TrayIcon> icons;
    std::set<std::wstring> livePictures;
    int recognised = 0;
    for (size_t b = 0; b < buttons.size(); ++b) {
        TrayIcon t;
        t.tip = buttons[b].tip, t.promoted = buttons[b].promoted, t.index = buttons[b].index, t.recordId = buttons[b].recordId;
        t.runtimeId = buttons[b].runtimeId, t.shell = session, t.matchMethod = tray::MethodName(buttons[b].method),
        t.fromRecord = buttons[b].method == tray::Method::Record;
        if (match[b] >= 0) {
            const tray_detail::Record& r = records[size_t(match[b])];
            t.exe = r.exe, t.packageFamily = !r.packageFamily.empty() ? r.packageFamily : ExtractPackageFamilyName(r.exe);
            t.order = r.order, ++recognised, livePictures.insert(r.id);
            auto& pic = ws.pictures[r.id];
            ResolveRecordPicture(r, t.recordId, pic, ws.nextImageVersion, allowAppIcon);
            t.imageVersion = pic.version, t.image = pic.image, t.inked = pic.inked, t.inkedOnLight = pic.inkedOnLight;
        }
        icons.push_back(std::move(t));
    }
    icons = tray_detail::InWindowsOrder(std::move(icons));
    std::erase_if(ws.pictures, [&](const auto& item) { return !livePictures.contains(item.first); });
    std::map<std::wstring, size_t> windowsOrder = BuildWindowsOrder(records);
    bool explorerChanged = false;
    {
        std::lock_guard g(mutex_);
        explorerChanged = !loaded_ || available != available_ || windowsOrder != windowsOrder_ || icons.size() != icons_.size() ||
                          !std::equal(icons.begin(), icons.end(), icons_.begin(), tray_detail::SameTrayIcon);
        windowsOrder_ = std::move(windowsOrder), icons_ = std::move(icons);
    }
    if (explorerChanged || session != lastReconcileSession_ || diagnostics.records != lastReconcileRecords_ || diagnostics.live != lastReconcileLive_) {
        lastReconcileSession_ = session, lastReconcileRecords_ = diagnostics.records, lastReconcileLive_ = diagnostics.live;
        Log(L"tray: reconcile records=%zu live=%zu aliases=%zu sharedPlace=%zu unknown=%zu uiaMs=%llu", diagnostics.records, diagnostics.live,
            diagnostics.aliases, diagnostics.shared, diagnostics.unknown, readMs);
    }
    if (diagnostics.records > 0 && diagnostics.live == 0)
        LogShellTrayWindows();
    LogTrayRefresh(explorerChanged, buttons.size(), recognised, ordered, buttons, records, match, GetTickCount64() - findStart, readMs, available);
    RebuildSnapshot(explorerChanged, available);
}

void TrayModel::Worker()
{
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    WorkerState ws;
    if (FAILED(CoCreateInstance(__uuidof(CUIAutomation8), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(ws.uia.put()))) &&
        FAILED(CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(ws.uia.put()))))
        Log(L"tray: UI Automation unavailable");
    if (auto options = ws.uia.try_as<IUIAutomation2>())
        options->put_ConnectionTimeout(250), options->put_TransactionTimeout(250);
    for (;;) {
        Job job;
        if (!DequeueWorkerJob(ws, job))
            break;
        if (job.remote && DispatchRemote(job))
            continue;
        if (job.resolveMeta) {
            RunMetaJob(job.metaExes);
            continue;
        }
        if (!ws.uia) {
            if (!job.refresh)
                PostMessageW(notify_, msg_, tray_detail::ShowOverflow(nullptr, stopEvent_) ? 2 : 3, 0);
            else if (!Loaded())
                RebuildSnapshot(true, false);
            continue;
        }
        const ULONGLONG findStart = GetTickCount64();
        if (job.systemTray) {
            PostMessageW(notify_, msg_, tray_detail::ShowOverflow(ws.uia.get(), stopEvent_) ? 5 : 3, 0);
            continue;
        }
        const auto session = tray_detail::ReadShellSession();
        if (!ws.recoveryStarted || session != ws.recoverySession)
            ws.recoveryStarted = true, ws.recoverySession = session, ws.retries = 5;
        if (job.refresh && ws.retries) {
            const unsigned delay = 500u << (5 - ws.retries--);
            ws.retryAt = std::chrono::steady_clock::now() + std::chrono::milliseconds(delay);
            Log(L"tray: shell recovery refresh scheduled delayMs=%u remaining=%u", delay, ws.retries);
        }
        job.refresh ? RunRefreshJob(ws, session, findStart) : RunClickJob(ws.uia.get(), job, session, findStart);
    }
    ws.uia = nullptr;
    winrt::uninit_apartment();
}

} // namespace atrium
