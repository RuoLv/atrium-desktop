// Reads, modifies and watches Windows' recent files list (File Explorer Home with Recent-folder fallback).
#pragma once

#include <windows.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace atrium::recent {

struct Entry {
    std::wstring path;
    std::wstring name;
    std::wstring folder;
    int64_t modifiedFileTime = 0; // UTC FILETIME ticks
};

enum class Source : uint8_t { ShellHome, RecentFolder };

struct LoadResult {
    Source source = Source::ShellHome;
    std::vector<Entry> entries;
};

struct PolicyState {
    std::optional<DWORD> startTrackDocs;
    std::optional<DWORD> hkcuNoRecentDocsHistory;
    std::optional<DWORD> hklmNoRecentDocsHistory;
};

// Pure helpers (unit-tested).
std::pair<std::wstring, std::wstring> SplitFileNameAndFolder(std::wstring_view path);
bool IsLocalDriveFilePath(std::wstring_view path);
bool IsRecentEnabled(const PolicyState& policy);
std::vector<Entry> OrderAndDedupeFallbackEntries(std::vector<Entry> candidates, size_t maxItems);

// Loads up to `limit` recent files: File Explorer's "Recent" (Home) first, in its order, then the
// rest of %APPDATA%\Microsoft\Windows\Recent newest first (Home lists only the latest twenty or so);
// the Recent folder alone when the shell list is unavailable. Safe on a background worker thread.
LoadResult Load(size_t limit = 100);
std::vector<Entry> LoadRecentFiles(size_t maxItems = 200);

// True when Windows' "Show recently opened items" is enabled and not blocked by policy.
bool Enabled();

// Adds, removes or clears entries in Windows' Recent list; never touches the target file itself.
bool Add(std::wstring_view path);
bool Remove(std::wstring_view path);
bool Clear();

// Watches Windows' Recent folder (and AutomaticDestinations) and posts `msg` to `notify` on changes.
class Watcher {
public:
    Watcher(HWND notify, UINT msg, std::wstring watchDirOverride = {});
    ~Watcher();
    Watcher(const Watcher&) = delete;
    Watcher& operator=(const Watcher&) = delete;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace atrium::recent
