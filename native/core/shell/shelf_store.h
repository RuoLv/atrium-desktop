// Persistent store for Sidebar's Shelf items (path + time added), stored in %LOCALAPPDATA%\Atrium\shelf.json.
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace atrium::shelf {

struct Item {
    std::wstring path;
    int64_t addedFileTime = 0; // UTC FILETIME ticks
    bool missing = false;      // flagged when the target no longer exists; item is kept
};

// Pure helpers (unit-tested).
std::wstring NormalizePath(std::wstring_view path);
bool ParseJson(std::wstring_view text, std::vector<Item>& out);
std::wstring SerializeJson(std::span<const Item> items);
bool AddEntry(std::vector<Item>& items, std::wstring_view path, int64_t addedFileTime);
bool RemoveEntry(std::vector<Item>& items, std::wstring_view path);

std::wstring DefaultPath();

class Store {
public:
    explicit Store(std::wstring filePath = {});

    bool Load();
    bool Save() const;
    void RefreshMissing();

    bool Add(std::wstring_view path, int64_t addedFileTime = 0);
    bool AddBatch(std::span<const std::wstring> paths, int64_t addedFileTime = 0);
    bool Remove(std::wstring_view path);
    bool Clear();

    const std::vector<Item>& Items() const { return items_; }
    const std::wstring& FilePath() const { return filePath_; }

private:
    std::wstring filePath_;
    std::vector<Item> items_;
};

} // namespace atrium::shelf
