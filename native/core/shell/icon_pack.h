// Icon packs: a folder of pictures that replaces the app icons on the Dock (taskbar), in the start
// menu, in Launchpad, on the Spotlight page's app results, on the menu bar's kept apps, on
// notification cards and on the Control Center's sound page, and the Dock's own entries
// (docs/ICON-PACKS.md). A pack is either described by its pack.json or "loose": every picture named
// after an app.
#pragma once

#include "icon_image.h"

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <utility>

namespace atrium {

// The Dock's own entries a pack may replace. The status ring, the input method letter, the
// now-playing bars and the Show Desktop slot are drawn live, so they are not slots.
enum class IconPackSlot { Start, Launchpad, Spotlight, Tray, Notifications, Stacks };

inline constexpr uint32_t kIconPackSchema = 1;
inline constexpr size_t kIconPackMaxIcons = 400;                          // app icons, a pack's own entries aside
inline constexpr uint64_t kIconPackMaxImageBytes = 8ull * 1024 * 1024;    // one picture
inline constexpr uint64_t kIconPackMaxTotalBytes = 64ull * 1024 * 1024;   // every picture in the pack
inline constexpr size_t kIconPackImageCacheCount = 256;
inline constexpr uint64_t kIconPackImageCacheBytes = 24ull * 1024 * 1024;

// What a pack is asked about (the same app may be known by any of these).
struct IconPackIdentity {
    std::wstring aumid;   // AppUserModelID, may be empty
    std::wstring exePath; // the executable behind the app, may be empty
    std::wstring path;    // the shortcut or pinned file, may be empty
    std::wstring name;    // the display name, may be empty
};

const wchar_t* IconPackSlotName(IconPackSlot slot);
// "start", "launchpad", "spotlight", "tray", "notifications", "stacks" (case-insensitive); false otherwise.
bool ParseIconPackSlot(std::wstring_view name, IconPackSlot& slot);
// True for the picture extensions a pack may use: png, ico, jpg/jpeg, webp, bmp, gif, tif/tiff.
bool IsIconPackImagePath(std::wstring_view path);
// A pack-relative path such as "icons/chrome.png": no drive, no rooted or UNC path, no ".."
// part, no control characters. Absolute paths are never taken from a pack.
bool IsSafeIconPackRelativePath(std::wstring_view path);
// Lowercase with whitespace removed: the form names and AUMIDs are compared in.
std::wstring FoldIconPackName(std::wstring_view text);
// Lowercase with '/' written '\': the form paths and file names are compared in.
std::wstring FoldIconPackPath(std::wstring_view path);
// <data>/Icons: where the Settings app installs packs and this process reads them.
std::wstring IconPackRoot(const std::wstring& dataDirectory);

class IconPack {
public:
    // Loads <root>/<id>. nullptr with `error` set when the folder is missing, unreadable, holds no
    // usable picture, or its pack.json is invalid.
    static std::shared_ptr<IconPack> Load(const std::wstring& root, const std::wstring& id, std::wstring* error = nullptr);
    // A folder that is itself a pack (tests, and the Settings app's preview of an import).
    static std::shared_ptr<IconPack> LoadDirectory(const std::wstring& directory, std::wstring* error = nullptr);

    const std::wstring& Id() const { return id_; }
    const std::wstring& Name() const { return name_; }
    const std::wstring& Root() const { return root_; }
    size_t IconCount() const { return appCount_; }
    // Changes with every pack loaded: callers fold it into their own image caches.
    uint64_t Revision() const { return revision_; }

    // The picture for an app, or empty when the pack does not match it. AUMID first, then the
    // shortcut or pinned path, then the display name, then the executable.
    std::wstring FileFor(const IconPackIdentity& identity) const;
    std::wstring FileForSlot(IconPackSlot slot) const;
    // The picture at `file`, decoded to a px square and kept in a bounded cache; a picture replaced
    // on disk (new file time) is read again. Empty when it cannot be read.
    IconImage Image(const std::wstring& file, int px);

private:
    struct CacheEntry {
        IconImage image;
        uint64_t used = 0;
        uint64_t stamp = 0;
    };
    using CacheKey = std::pair<std::wstring, int>;

    static std::shared_ptr<IconPack> LoadFrom(const std::wstring& directory, std::wstring id, std::wstring* error);
    bool ReadManifest(const std::wstring& path, std::wstring& error);
    bool ScanLoose(std::wstring& error);
    void AddToken(const std::wstring& token, const std::wstring& file);
    bool AddPicture(const std::wstring& file, std::wstring& error);

    std::wstring id_, name_, root_;
    uint64_t revision_ = 0;
    size_t appCount_ = 0;
    uint64_t totalBytes_ = 0;
    std::map<std::wstring, std::wstring, std::less<>> byToken_;
    std::map<IconPackSlot, std::wstring> slots_;
    std::set<std::wstring, std::less<>> appFiles_;  // folded paths, so a picture matches once
    std::set<std::wstring, std::less<>> slotFiles_; // folded paths the pack's own entries use
    std::set<std::wstring, std::less<>> counted_;   // folded paths whose bytes are counted
    mutable std::mutex cacheMutex_;
    std::map<CacheKey, CacheEntry> cache_;
    uint64_t cacheBytes_ = 0, cacheUse_ = 0;
};

} // namespace atrium
