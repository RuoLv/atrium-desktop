// Internal storage, index serialization and LRU thumbnail cache for Atrium's local clipboard.
#pragma once

#include "icon_image.h"
#include "shell/clipboard_history.h"

#include <cstdint>
#include <list>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace atrium::clipboard {

inline constexpr float kImageMaxWDip = 352.f;
inline constexpr float kImageMaxHDip = 160.f;
inline constexpr uint32_t kMaxImageBytes = 16u * 1024u * 1024u;
inline constexpr size_t kMaxDibReadBytes = 128u * 1024u * 1024u;
inline constexpr size_t kMaxThumbnailCache = 32;

struct StoredEntry {
    std::wstring id;
    int64_t timestampFileTime = 0;
    ItemKind kind = ItemKind::Other;
    std::wstring hash;
    std::wstring textPreview;
    std::wstring dataFile;
    uint64_t dataBytes = 0;
    int imageWidth = 0;
    int imageHeight = 0;
    std::vector<std::wstring> files;
};

struct StoredIndex {
    int version = 1;
    std::vector<StoredEntry> entries;
};

// Pure helpers (unit-tested).
bool IsSafeEntryFileName(std::wstring_view name);
std::wstring SerializeIndexJson(const StoredIndex& index);
bool ParseIndexJson(std::wstring_view text, StoredIndex& out);
bool UpsertEntry(std::vector<StoredEntry>& entries, StoredEntry entry, std::wstring* existingIdOut = nullptr);
std::vector<StoredEntry> TrimEntriesToLimit(std::vector<StoredEntry>& entries, size_t limit);
std::string WideToUtf8(std::wstring_view text);
std::wstring Utf8ToWide(std::string_view bytes);
std::wstring HashContentSha256(ItemKind kind, const void* data, size_t size);
std::wstring HashFilesSha256(const std::vector<std::wstring>& files);

// Bounded LRU cache keeping only thumbnails requested by the UI.
class ThumbnailCache {
public:
    explicit ThumbnailCache(size_t capacity = kMaxThumbnailCache);

    size_t Capacity() const { return capacity_; }
    size_t Size() const { return map_.size(); }
    void SetCapacity(size_t capacity);

    std::optional<IconImage> Get(const std::wstring& id, int maxW, int maxH);
    std::optional<IconImage> Peek(const std::wstring& id, int maxW, int maxH) const;
    void Put(const std::wstring& id, int maxW, int maxH, IconImage image);
    void Erase(const std::wstring& id);
    void PruneToIds(const std::vector<std::wstring>& liveIds);
    std::vector<std::wstring> CachedIds() const;
    void Clear();

private:
    struct Entry {
        std::wstring id;
        int maxW = 0;
        int maxH = 0;
        IconImage image;
    };

    size_t capacity_ = kMaxThumbnailCache;
    std::list<Entry> lru_;
    std::unordered_map<std::wstring, std::list<Entry>::iterator> map_;
};

// Disk store under %LOCALAPPDATA%\Atrium\clipboard\ (or a custom directory for tests).
class ClipboardDiskStore {
public:
    explicit ClipboardDiskStore(std::wstring dir = {});

    const std::wstring& Dir() const { return dir_; }
    const std::vector<StoredEntry>& Entries() const { return index_.entries; }
    uint64_t TotalBytes() const { return totalBytes_; }

    bool Load(size_t limit);
    bool AddText(std::wstring_view fullText, int64_t timestamp, size_t limit, std::wstring& outId, bool& outDeduped, std::vector<std::wstring>& outTrimmedIds);
    bool AddPng(std::vector<uint8_t> pngBytes, int width, int height, int64_t timestamp, size_t limit, std::wstring& outId, bool& outDeduped,
                std::vector<std::wstring>& outTrimmedIds);
    bool AddFiles(std::vector<std::wstring> paths, int64_t timestamp, size_t limit, std::wstring& outId, bool& outDeduped,
                  std::vector<std::wstring>& outTrimmedIds);
    bool TouchToTop(const std::wstring& id, int64_t timestamp);
    bool Remove(const std::wstring& id);
    void Clear();
    bool SetLimit(size_t limit, std::vector<std::wstring>& outTrimmedIds);

    const StoredEntry* Find(const std::wstring& id) const;
    bool ReadEntryText(const std::wstring& id, std::wstring& outText) const;
    bool ReadEntryPng(const std::wstring& id, std::vector<uint8_t>& outBytes) const;

private:
    bool AddContentFileEntry(StoredEntry entry, std::wstring_view ext, const std::vector<uint8_t>& fileBytes, size_t limit, std::wstring& outId,
                             bool& outDeduped, std::vector<std::wstring>& outTrimmedIds);
    std::wstring IndexPath() const;
    std::wstring EntryPath(std::wstring_view fileName) const;
    std::wstring NewEntryId() const;
    bool SaveIndex();
    void RefreshTotalBytes();
    void DeleteEntryFile(std::wstring_view fileName) const;

    std::wstring dir_;
    StoredIndex index_;
    uint64_t totalBytes_ = 0;
};

} // namespace atrium::clipboard
