// Clipboard history sources (system WinRT history and Atrium's local store),
// running on dedicated worker threads so UI painting never blocks.
#pragma once

#include "icon_image.h"

#include <windows.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace atrium::clipboard {

enum class ItemKind { Text, Image, Files, Other };
enum class Status { Ok, Disabled, AccessDenied };

struct Item {
    std::wstring id;
    int64_t timestampFileTime = 0; // UTC FILETIME (100 ns ticks since 1601-01-01)
    ItemKind kind = ItemKind::Other;
    std::wstring text; // preview text (first <= 1000 chars)
    IconImage image;   // scaled premultiplied BGRA thumbnail
    std::vector<std::wstring> files;
    uint64_t imageBytes = 0; // encoded image byte size (0 for non-images)
    int imageWidth = 0;      // original image pixel width (0 if unknown)
    int imageHeight = 0;     // original image pixel height (0 if unknown)
};

struct Snapshot {
    Status status = Status::Ok;
    std::vector<Item> items;
    uint64_t bytes = 0;       // space used on disk, or approximate sum for the system source
    bool approximate = false; // true for the system source
    bool paused = false;
};

struct FormatEntry {
    uint32_t id = 0;
    std::wstring name;
    std::optional<uint32_t> dwordValue;
};

// Pure helpers (unit-tested).
std::wstring ClipTextPreview(std::wstring_view raw, size_t maxChars = 1000);
std::pair<int, int> FitImageBounds(int srcW, int srcH, int maxW, int maxH);
bool ShouldExcludeClipboard(const std::vector<FormatEntry>& formats);
ItemKind PickClipboardKind(const std::vector<FormatEntry>& formats);
size_t NormalizeClipboardLimit(int limit);

// An entry's full content, read when it is dragged out: the text, or the image as PNG.
struct Content {
    std::wstring text;
    std::vector<uint8_t> png;
};

class Source {
public:
    Source() = default;
    Source(const Source&) = delete;
    Source& operator=(const Source&) = delete;
    virtual ~Source() = default;

    virtual void RequestRefresh(float scale) = 0;
    virtual void RequestThumbnails(const std::vector<std::wstring>& ids, float scale)
    {
        static_cast<void>(ids);
        static_cast<void>(scale);
    }
    virtual void Remove(std::wstring id) = 0;
    virtual void Clear() = 0;
    virtual void Activate(std::wstring id) = 0;
    // Blocks for the worker's answer (at most a couple of seconds); empty when the entry is gone.
    virtual Content Fetch(const std::wstring& id) = 0;
    virtual void SetPaused(bool paused) { static_cast<void>(paused); }
    virtual void SetLimit(size_t limit) { static_cast<void>(limit); }
};

class Watcher final : public Source {
public:
    // readyMsg receives TakePosted<Snapshot>(lParam); pasteDoneMsg receives wParam = 1 on success.
    Watcher(HWND notify, UINT readyMsg, UINT pasteDoneMsg);
    ~Watcher() override;
    Watcher(const Watcher&) = delete;
    Watcher& operator=(const Watcher&) = delete;

    void RequestRefresh(float scale) override;
    void Remove(std::wstring id) override;
    void Clear() override;
    void Activate(std::wstring id) override;
    Content Fetch(const std::wstring& id) override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

class AtriumClipboard final : public Source {
public:
    static constexpr size_t kDefaultLimit = 200;

    // readyMsg receives TakePosted<Snapshot>(lParam); pasteDoneMsg receives wParam = 1 on success.
    // storageDir defaults to %LOCALAPPDATA%\Atrium\clipboard when empty.
    AtriumClipboard(HWND notify, UINT readyMsg, UINT pasteDoneMsg, size_t limit = kDefaultLimit, bool paused = false, std::wstring storageDir = {});
    ~AtriumClipboard() override;
    AtriumClipboard(const AtriumClipboard&) = delete;
    AtriumClipboard& operator=(const AtriumClipboard&) = delete;

    void RequestRefresh(float scale) override;
    void RequestThumbnails(const std::vector<std::wstring>& ids, float scale) override;
    void Remove(std::wstring id) override;
    void Clear() override;
    void Activate(std::wstring id) override;
    Content Fetch(const std::wstring& id) override;
    void SetPaused(bool paused) override;
    void SetLimit(size_t limit) override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace atrium::clipboard
