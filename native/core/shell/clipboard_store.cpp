// Storage, index JSON, SHA-256 deduplication and LRU thumbnail cache for Atrium's clipboard.
#include "shell/clipboard_store.h"

#include "log.h"
#include "settings.h"

#include <windows.h>
#include <bcrypt.h>
#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cwchar>
#include <filesystem>
#include <limits>
#include <unordered_set>

namespace atrium::clipboard {

namespace json = winrt::Windows::Data::Json;

namespace {

constexpr int kIndexVersion = 1;

std::wstring DefaultStorageDirectory()
{
    const std::wstring base = DataDirectory();
    return base.empty() ? std::wstring{} : base + L"\\clipboard";
}

bool AsciiEqualIgnoreCase(std::wstring_view a, std::wstring_view b)
{
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i) {
        auto lower = [](wchar_t c) { return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + (L'a' - L'A')) : c; };
        if (lower(a[i]) != lower(b[i]))
            return false;
    }
    return true;
}

bool IsSafeId(std::wstring_view id)
{
    if (id.empty() || id.size() > 96)
        return false;
    return std::ranges::all_of(
        id, [](wchar_t ch) { return (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z') || (ch >= L'0' && ch <= L'9') || ch == L'-' || ch == L'_'; });
}

const wchar_t* KindToString(ItemKind kind)
{
    switch (kind) {
    case ItemKind::Text: return L"text";
    case ItemKind::Image: return L"image";
    case ItemKind::Files: return L"files";
    case ItemKind::Other: return L"other";
    }
    return L"other";
}

ItemKind ParseKindString(std::wstring_view s)
{
    if (s == L"text")
        return ItemKind::Text;
    if (s == L"image")
        return ItemKind::Image;
    if (s == L"files")
        return ItemKind::Files;
    return ItemKind::Other;
}

std::wstring ReadJsonStr(const json::JsonObject& o, const wchar_t* key)
{
    if (!o.HasKey(key))
        return {};
    const auto v = o.GetNamedValue(key);
    return v.ValueType() == json::JsonValueType::String ? std::wstring(v.GetString()) : std::wstring{};
}

bool ReadJsonInt64(const json::JsonObject& o, const wchar_t* key, int64_t& out)
{
    if (!o.HasKey(key))
        return false;
    const auto v = o.GetNamedValue(key);
    if (v.ValueType() == json::JsonValueType::Number) {
        const double d = v.GetNumber();
        if (!std::isfinite(d) || std::floor(d) != d || d < 0.0 || d > 9007199254740991.0)
            return false;
        out = static_cast<int64_t>(d);
        return true;
    }
    if (v.ValueType() != json::JsonValueType::String)
        return false;
    const std::wstring s(v.GetString());
    if (s.empty() || s.size() > 20 || !std::ranges::all_of(s, [](wchar_t ch) { return ch >= L'0' && ch <= L'9'; }))
        return false;
    wchar_t* end = nullptr;
    errno = 0;
    const unsigned long long parsed = std::wcstoull(s.c_str(), &end, 10);
    if (errno != 0 || end == s.c_str() || *end != L'\0' || parsed > static_cast<unsigned long long>((std::numeric_limits<int64_t>::max)()))
        return false;
    out = static_cast<int64_t>(parsed);
    return true;
}

bool ReadJsonUint64(const json::JsonObject& o, const wchar_t* key, uint64_t& out)
{
    if (!o.HasKey(key))
        return false;
    const auto v = o.GetNamedValue(key);
    if (v.ValueType() == json::JsonValueType::Number) {
        const double d = v.GetNumber();
        if (!std::isfinite(d) || std::floor(d) != d || d < 0.0 || d > 9007199254740991.0)
            return false;
        out = static_cast<uint64_t>(d);
        return true;
    }
    if (v.ValueType() != json::JsonValueType::String)
        return false;
    const std::wstring s(v.GetString());
    if (s.empty() || s.size() > 20 || !std::ranges::all_of(s, [](wchar_t ch) { return ch >= L'0' && ch <= L'9'; }))
        return false;
    wchar_t* end = nullptr;
    errno = 0;
    const unsigned long long parsed = std::wcstoull(s.c_str(), &end, 10);
    if (errno != 0 || end == s.c_str() || *end != L'\0')
        return false;
    out = static_cast<uint64_t>(parsed);
    return true;
}

int ReadJsonInt(const json::JsonObject& o, const wchar_t* key, int fallback = 0)
{
    if (!o.HasKey(key))
        return fallback;
    const auto v = o.GetNamedValue(key);
    if (v.ValueType() != json::JsonValueType::Number)
        return fallback;
    const double d = v.GetNumber();
    if (!std::isfinite(d) || std::floor(d) != d || d < 0.0 || d > static_cast<double>((std::numeric_limits<int>::max)()))
        return fallback;
    return static_cast<int>(d);
}

std::optional<uint64_t> FileSizeOnDisk(const std::wstring& path)
{
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) || (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
        return std::nullopt;
    return (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
}

bool WriteBinaryFileAtomic(const std::wstring& path, const std::vector<uint8_t>& bytes)
{
    static std::atomic<uint64_t> seq{0};
    const std::wstring tmp =
        path + L"." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(seq.fetch_add(1, std::memory_order_relaxed)) + L".tmp";
    HANDLE file = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    size_t offset = 0;
    bool ok = true;
    while (offset < bytes.size()) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(bytes.size() - offset, 64u * 1024u * 1024u));
        DWORD written = 0;
        if (!WriteFile(file, bytes.data() + offset, chunk, &written, nullptr) || written != chunk) {
            ok = false;
            break;
        }
        offset += written;
    }
    if (ok)
        ok = FlushFileBuffers(file) != FALSE;
    CloseHandle(file);
    if (!ok) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

bool ReadBinaryFile(const std::wstring& path, size_t maxBytes, std::vector<uint8_t>& outBytes)
{
    outBytes.clear();
    HANDLE file =
        CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 || static_cast<uint64_t>(size.QuadPart) > maxBytes) {
        CloseHandle(file);
        return false;
    }
    outBytes.resize(static_cast<size_t>(size.QuadPart));
    size_t offset = 0;
    bool ok = true;
    while (offset < outBytes.size()) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(outBytes.size() - offset, 64u * 1024u * 1024u));
        DWORD read = 0;
        if (!ReadFile(file, outBytes.data() + offset, chunk, &read, nullptr) || read == 0) {
            ok = false;
            break;
        }
        offset += read;
    }
    CloseHandle(file);
    if (!ok)
        outBytes.clear();
    return ok;
}

struct Sha256Alg {
    BCRYPT_ALG_HANDLE h = nullptr;
    Sha256Alg() { BCryptOpenAlgorithmProvider(&h, BCRYPT_SHA256_ALGORITHM, nullptr, 0); }
    Sha256Alg(const Sha256Alg&) = delete;
    Sha256Alg& operator=(const Sha256Alg&) = delete;
    ~Sha256Alg()
    {
        if (h)
            BCryptCloseAlgorithmProvider(h, 0);
    }
};

struct ScopedHashHandle {
    BCRYPT_HASH_HANDLE h = nullptr;
    ScopedHashHandle() = default;
    ScopedHashHandle(const ScopedHashHandle&) = delete;
    ScopedHashHandle& operator=(const ScopedHashHandle&) = delete;
    ~ScopedHashHandle()
    {
        if (h)
            BCryptDestroyHash(h);
    }
};

const Sha256Alg& SharedSha256()
{
    static const Sha256Alg kAlg;
    return kAlg;
}

std::wstring DigestToHex(const std::array<uint8_t, 32>& digest)
{
    static constexpr wchar_t kHex[] = L"0123456789abcdef";
    std::wstring out;
    out.reserve(digest.size() * 2);
    for (uint8_t b : digest) {
        out.push_back(kHex[(b >> 4) & 0x0Fu]);
        out.push_back(kHex[b & 0x0Fu]);
    }
    return out;
}

bool HashDataChunks(BCRYPT_HASH_HANDLE hash, const uint8_t* ptr, size_t size)
{
    size_t offset = 0;
    while (offset < size) {
        const ULONG chunk = static_cast<ULONG>(std::min<size_t>(size - offset, 64u * 1024u * 1024u));
        if (BCryptHashData(hash, const_cast<PUCHAR>(ptr + offset), chunk, 0) < 0)
            return false;
        offset += chunk;
    }
    return true;
}

} // namespace

bool ShouldExcludeClipboard(const std::vector<FormatEntry>& formats)
{
    return std::ranges::any_of(formats, [](const FormatEntry& fmt) {
        return AsciiEqualIgnoreCase(fmt.name, L"ExcludeClipboardContentFromMonitorProcessing") || AsciiEqualIgnoreCase(fmt.name, L"Clipboard Viewer Ignore") ||
               (AsciiEqualIgnoreCase(fmt.name, L"CanIncludeInClipboardHistory") && fmt.dwordValue && *fmt.dwordValue == 0u);
    });
}

ItemKind PickClipboardKind(const std::vector<FormatEntry>& formats)
{
    bool hasImage = false;
    bool hasText = false;
    for (const FormatEntry& fmt : formats) {
        if (fmt.id == CF_HDROP)
            return ItemKind::Files;
        if (fmt.id == CF_DIBV5 || fmt.id == CF_DIB || AsciiEqualIgnoreCase(fmt.name, L"PNG"))
            hasImage = true;
        else if (fmt.id == CF_UNICODETEXT)
            hasText = true;
    }
    if (hasImage)
        return ItemKind::Image;
    if (hasText)
        return ItemKind::Text;
    return ItemKind::Other;
}

size_t NormalizeClipboardLimit(int limit)
{
    if (limit == 100 || limit == 200 || limit == 500 || limit == 1000)
        return static_cast<size_t>(limit);
    return AtriumClipboard::kDefaultLimit;
}

bool IsSafeEntryFileName(std::wstring_view name)
{
    if (name.size() < 5 || name.size() > 128 || name.front() == L'.')
        return false;
    if (!name.ends_with(L".txt") && !name.ends_with(L".png"))
        return false;
    if (name.find(L"..") != std::wstring_view::npos)
        return false;
    return std::ranges::all_of(name, [](wchar_t ch) {
        return (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z') || (ch >= L'0' && ch <= L'9') || ch == L'-' || ch == L'_' || ch == L'.';
    });
}

std::wstring SerializeIndexJson(const StoredIndex& index)
{
    json::JsonObject root;
    root.SetNamedValue(L"version", json::JsonValue::CreateNumberValue(index.version));
    json::JsonArray arr;
    for (const StoredEntry& e : index.entries) {
        if (e.id.empty() || e.kind == ItemKind::Other)
            continue;
        json::JsonObject obj;
        obj.SetNamedValue(L"id", json::JsonValue::CreateStringValue(e.id));
        obj.SetNamedValue(L"kind", json::JsonValue::CreateStringValue(KindToString(e.kind)));
        obj.SetNamedValue(L"timestamp", json::JsonValue::CreateStringValue(std::to_wstring(e.timestampFileTime)));
        if (!e.hash.empty())
            obj.SetNamedValue(L"hash", json::JsonValue::CreateStringValue(e.hash));
        if (e.kind == ItemKind::Text) {
            obj.SetNamedValue(L"preview", json::JsonValue::CreateStringValue(e.textPreview));
            obj.SetNamedValue(L"file", json::JsonValue::CreateStringValue(e.dataFile));
            obj.SetNamedValue(L"bytes", json::JsonValue::CreateStringValue(std::to_wstring(e.dataBytes)));
        } else if (e.kind == ItemKind::Image) {
            obj.SetNamedValue(L"file", json::JsonValue::CreateStringValue(e.dataFile));
            obj.SetNamedValue(L"bytes", json::JsonValue::CreateStringValue(std::to_wstring(e.dataBytes)));
            if (e.imageWidth > 0 && e.imageHeight > 0) {
                obj.SetNamedValue(L"width", json::JsonValue::CreateNumberValue(e.imageWidth));
                obj.SetNamedValue(L"height", json::JsonValue::CreateNumberValue(e.imageHeight));
            }
        } else if (e.kind == ItemKind::Files) {
            json::JsonArray filesArr;
            for (const std::wstring& path : e.files)
                filesArr.Append(json::JsonValue::CreateStringValue(path));
            obj.SetNamedValue(L"files", filesArr);
        }
        arr.Append(obj);
    }
    root.SetNamedValue(L"entries", arr);
    return std::wstring(root.Stringify());
}

bool ParseIndexEntry(const json::JsonObject& obj, std::unordered_set<std::wstring>& seenIds, StoredEntry& e)
{
    e = {};
    e.id = ReadJsonStr(obj, L"id");
    e.kind = ParseKindString(ReadJsonStr(obj, L"kind"));
    if (!IsSafeId(e.id) || e.kind == ItemKind::Other || !seenIds.insert(e.id).second)
        return false;
    if (!ReadJsonInt64(obj, L"timestamp", e.timestampFileTime))
        e.timestampFileTime = 0;
    e.hash = ReadJsonStr(obj, L"hash");
    if (e.kind == ItemKind::Text) {
        e.textPreview = ReadJsonStr(obj, L"preview");
        e.dataFile = ReadJsonStr(obj, L"file");
        if (!IsSafeEntryFileName(e.dataFile) || !e.dataFile.ends_with(L".txt"))
            return false;
        ReadJsonUint64(obj, L"bytes", e.dataBytes);
        return true;
    }
    if (e.kind == ItemKind::Image) {
        e.dataFile = ReadJsonStr(obj, L"file");
        if (!IsSafeEntryFileName(e.dataFile) || !e.dataFile.ends_with(L".png"))
            return false;
        ReadJsonUint64(obj, L"bytes", e.dataBytes);
        e.imageWidth = ReadJsonInt(obj, L"width", 0);
        e.imageHeight = ReadJsonInt(obj, L"height", 0);
        return true;
    }
    if (!obj.HasKey(L"files") || obj.GetNamedValue(L"files").ValueType() != json::JsonValueType::Array)
        return false;
    for (const auto& fv : obj.GetNamedArray(L"files")) {
        if (fv.ValueType() == json::JsonValueType::String) {
            std::wstring p(fv.GetString());
            if (!p.empty())
                e.files.push_back(std::move(p));
        }
    }
    return !e.files.empty();
}

bool ParseIndexJson(std::wstring_view text, StoredIndex& out)
{
    out = {};
    json::JsonObject root{nullptr};
    if (text.empty() || !json::JsonObject::TryParse(text, root))
        return false;
    const int ver = ReadJsonInt(root, L"version", 0);
    if (ver <= 0 || ver > kIndexVersion)
        return false;
    if (!root.HasKey(L"entries") || root.GetNamedValue(L"entries").ValueType() != json::JsonValueType::Array)
        return false;

    out.version = ver;
    std::unordered_set<std::wstring> seenIds;
    for (const auto& val : root.GetNamedArray(L"entries")) {
        if (val.ValueType() != json::JsonValueType::Object)
            continue;
        StoredEntry e;
        if (ParseIndexEntry(val.GetObject(), seenIds, e))
            out.entries.push_back(std::move(e));
    }
    return true;
}

bool UpsertEntry(std::vector<StoredEntry>& entries, StoredEntry entry, std::wstring* existingIdOut)
{
    if (!entry.hash.empty()) {
        for (size_t i = 0; i < entries.size(); ++i) {
            if (entries[i].hash == entry.hash) {
                entries[i].timestampFileTime = entry.timestampFileTime;
                if (i != 0)
                    std::rotate(entries.begin(), entries.begin() + static_cast<ptrdiff_t>(i), entries.begin() + static_cast<ptrdiff_t>(i + 1));
                if (existingIdOut)
                    *existingIdOut = entries.front().id;
                return true;
            }
        }
    }
    entries.insert(entries.begin(), std::move(entry));
    if (existingIdOut)
        *existingIdOut = entries.front().id;
    return false;
}

std::vector<StoredEntry> TrimEntriesToLimit(std::vector<StoredEntry>& entries, size_t limit)
{
    std::vector<StoredEntry> dropped;
    if (entries.size() <= limit)
        return dropped;
    dropped.assign(std::make_move_iterator(entries.begin() + static_cast<ptrdiff_t>(limit)), std::make_move_iterator(entries.end()));
    entries.erase(entries.begin() + static_cast<ptrdiff_t>(limit), entries.end());
    return dropped;
}

std::string WideToUtf8(std::wstring_view text)
{
    if (text.empty())
        return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0)
        return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(std::string_view bytes)
{
    if (bytes.size() >= 3 && bytes.starts_with("\xEF\xBB\xBF"))
        bytes.remove_prefix(3);
    if (bytes.empty())
        return {};
    const int needed = MultiByteToWideChar(CP_UTF8, 0, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0);
    if (needed <= 0)
        return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, bytes.data(), static_cast<int>(bytes.size()), out.data(), needed);
    return out;
}

std::wstring HashContentSha256(ItemKind kind, const void* data, size_t size)
{
    const auto& alg = SharedSha256();
    if (!alg.h)
        return {};
    ScopedHashHandle hash;
    if (BCryptCreateHash(alg.h, &hash.h, nullptr, 0, nullptr, 0, 0) < 0)
        return {};
    const char tag = kind == ItemKind::Text ? 'T' : kind == ItemKind::Image ? 'I' : kind == ItemKind::Files ? 'F' : 'O';
    const std::array<uint8_t, 2> prefix{static_cast<uint8_t>(tag), static_cast<uint8_t>(':')};
    if (BCryptHashData(hash.h, const_cast<PUCHAR>(prefix.data()), static_cast<ULONG>(prefix.size()), 0) < 0)
        return {};
    if (data && size > 0 && !HashDataChunks(hash.h, static_cast<const uint8_t*>(data), size))
        return {};
    std::array<uint8_t, 32> digest{};
    if (BCryptFinishHash(hash.h, digest.data(), static_cast<ULONG>(digest.size()), 0) < 0)
        return {};
    return DigestToHex(digest);
}

std::wstring HashFilesSha256(const std::vector<std::wstring>& files)
{
    const auto& alg = SharedSha256();
    if (!alg.h)
        return {};
    ScopedHashHandle hash;
    if (BCryptCreateHash(alg.h, &hash.h, nullptr, 0, nullptr, 0, 0) < 0)
        return {};
    const std::array<uint8_t, 2> prefix{static_cast<uint8_t>('F'), static_cast<uint8_t>(':')};
    if (BCryptHashData(hash.h, const_cast<PUCHAR>(prefix.data()), static_cast<ULONG>(prefix.size()), 0) < 0)
        return {};
    const uint8_t sep = 0;
    for (const std::wstring& path : files) {
        const std::string utf8 = WideToUtf8(path);
        if (!utf8.empty() && !HashDataChunks(hash.h, reinterpret_cast<const uint8_t*>(utf8.data()), utf8.size()))
            return {};
        if (BCryptHashData(hash.h, const_cast<PUCHAR>(&sep), 1, 0) < 0)
            return {};
    }
    std::array<uint8_t, 32> digest{};
    if (BCryptFinishHash(hash.h, digest.data(), static_cast<ULONG>(digest.size()), 0) < 0)
        return {};
    return DigestToHex(digest);
}

ThumbnailCache::ThumbnailCache(size_t capacity) : capacity_(capacity) {}

void ThumbnailCache::SetCapacity(size_t capacity)
{
    capacity_ = capacity;
    while (map_.size() > capacity_ && !lru_.empty()) {
        map_.erase(lru_.back().id);
        lru_.pop_back();
    }
}

std::optional<IconImage> ThumbnailCache::Get(const std::wstring& id, int maxW, int maxH)
{
    const auto it = map_.find(id);
    if (it == map_.end() || it->second->maxW != maxW || it->second->maxH != maxH)
        return std::nullopt;
    lru_.splice(lru_.begin(), lru_, it->second);
    return it->second->image;
}

std::optional<IconImage> ThumbnailCache::Peek(const std::wstring& id, int maxW, int maxH) const
{
    const auto it = map_.find(id);
    if (it == map_.end() || it->second->maxW != maxW || it->second->maxH != maxH)
        return std::nullopt;
    return it->second->image;
}

void ThumbnailCache::Put(const std::wstring& id, int maxW, int maxH, IconImage image)
{
    if (capacity_ == 0 || image.Empty())
        return;
    if (const auto it = map_.find(id); it != map_.end()) {
        it->second->maxW = maxW;
        it->second->maxH = maxH;
        it->second->image = std::move(image);
        lru_.splice(lru_.begin(), lru_, it->second);
        return;
    }
    while (map_.size() >= capacity_ && !lru_.empty()) {
        map_.erase(lru_.back().id);
        lru_.pop_back();
    }
    lru_.push_front({id, maxW, maxH, std::move(image)});
    map_[id] = lru_.begin();
}

void ThumbnailCache::Erase(const std::wstring& id)
{
    const auto it = map_.find(id);
    if (it == map_.end())
        return;
    lru_.erase(it->second);
    map_.erase(it);
}

void ThumbnailCache::PruneToIds(const std::vector<std::wstring>& liveIds)
{
    std::unordered_set<std::wstring_view> keep;
    keep.reserve(liveIds.size());
    for (const std::wstring& id : liveIds)
        keep.insert(id);
    for (auto it = lru_.begin(); it != lru_.end();) {
        if (!keep.contains(it->id)) {
            map_.erase(it->id);
            it = lru_.erase(it);
        } else {
            ++it;
        }
    }
}

std::vector<std::wstring> ThumbnailCache::CachedIds() const
{
    std::vector<std::wstring> out;
    out.reserve(lru_.size());
    for (const Entry& e : lru_)
        out.push_back(e.id);
    return out;
}

void ThumbnailCache::Clear()
{
    map_.clear();
    lru_.clear();
}

ClipboardDiskStore::ClipboardDiskStore(std::wstring dir) : dir_(dir.empty() ? DefaultStorageDirectory() : std::move(dir)) {}

std::wstring ClipboardDiskStore::IndexPath() const { return dir_.empty() ? std::wstring{} : dir_ + L"\\index.json"; }

std::wstring ClipboardDiskStore::EntryPath(std::wstring_view fileName) const
{
    return (dir_.empty() || fileName.empty()) ? std::wstring{} : dir_ + L"\\" + std::wstring(fileName);
}

std::wstring ClipboardDiskStore::NewEntryId() const
{
    std::array<uint8_t, 12> rnd{};
    for (;;) {
        if (BCryptGenRandom(nullptr, rnd.data(), static_cast<ULONG>(rnd.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) {
            static std::atomic<uint64_t> fallback{0};
            const uint64_t seq = fallback.fetch_add(1, std::memory_order_relaxed);
            FILETIME ft{};
            GetSystemTimeAsFileTime(&ft);
            const uint64_t ticks = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
            return std::to_wstring(ticks) + L"-" + std::to_wstring(seq);
        }
        static constexpr wchar_t kHex[] = L"0123456789abcdef";
        std::wstring id;
        id.reserve(rnd.size() * 2);
        for (uint8_t b : rnd) {
            id.push_back(kHex[(b >> 4) & 0x0Fu]);
            id.push_back(kHex[b & 0x0Fu]);
        }
        if (!Find(id))
            return id;
    }
}

void ClipboardDiskStore::DeleteEntryFile(std::wstring_view fileName) const
{
    if (!IsSafeEntryFileName(fileName))
        return;
    const std::wstring path = EntryPath(fileName);
    if (!path.empty())
        DeleteFileW(path.c_str());
}

void ClipboardDiskStore::RefreshTotalBytes()
{
    totalBytes_ = 0;
    if (index_.entries.empty())
        return;
    if (const auto idxSz = FileSizeOnDisk(IndexPath()))
        totalBytes_ += *idxSz;
    for (const StoredEntry& e : index_.entries)
        totalBytes_ += e.dataBytes;
}

bool ClipboardDiskStore::SaveIndex()
{
    if (dir_.empty())
        return false;
    std::error_code ec;
    std::filesystem::create_directories(dir_, ec);
    if (index_.entries.empty()) {
        DeleteFileW(IndexPath().c_str());
        totalBytes_ = 0;
        return true;
    }
    if (!WriteTextFile(IndexPath(), SerializeIndexJson(index_))) {
        Log(L"clipboard: failed to save %s (%lu)", IndexPath().c_str(), GetLastError());
        return false;
    }
    RefreshTotalBytes();
    return true;
}

bool ClipboardDiskStore::Load(size_t limit)
{
    index_ = {};
    totalBytes_ = 0;
    if (dir_.empty())
        return false;
    std::error_code ec;
    std::filesystem::create_directories(dir_, ec);

    std::vector<std::wstring> diskContentFiles;
    for (const auto& item : std::filesystem::directory_iterator(dir_, ec)) {
        if (ec || !item.is_regular_file(ec))
            continue;
        const std::wstring name = item.path().filename().wstring();
        if (name.ends_with(L".tmp"))
            DeleteFileW(item.path().c_str());
        else if (IsSafeEntryFileName(name))
            diskContentFiles.push_back(name);
    }

    const std::wstring idxPath = IndexPath();
    const bool idxExists = FileSizeOnDisk(idxPath).has_value();
    bool parsedOk = true;
    if (idxExists) {
        const std::wstring raw = ReadTextFile(idxPath);
        if (raw.empty() || !ParseIndexJson(raw, index_)) {
            Log(L"clipboard: corrupt index %s, resetting local store", idxPath.c_str());
            index_ = {};
            DeleteFileW(idxPath.c_str());
            parsedOk = false;
        }
    }

    bool dirty = false;
    std::vector<StoredEntry> validEntries;
    validEntries.reserve(index_.entries.size());
    for (StoredEntry& e : index_.entries) {
        if (e.kind == ItemKind::Text || e.kind == ItemKind::Image) {
            const auto sz = FileSizeOnDisk(EntryPath(e.dataFile));
            if (!sz) {
                dirty = true;
                continue;
            }
            e.dataBytes = *sz;
        } else {
            e.dataBytes = 0;
        }
        validEntries.push_back(std::move(e));
    }
    index_.entries = std::move(validEntries);

    if (!TrimEntriesToLimit(index_.entries, limit).empty())
        dirty = true;

    std::unordered_set<std::wstring> referenced;
    referenced.reserve(index_.entries.size());
    for (const StoredEntry& e : index_.entries)
        if (!e.dataFile.empty())
            referenced.insert(e.dataFile);

    for (const std::wstring& name : diskContentFiles) {
        if (!referenced.contains(name))
            DeleteEntryFile(name);
    }

    if (dirty && idxExists && parsedOk)
        SaveIndex();
    else
        RefreshTotalBytes();
    return parsedOk;
}

bool ClipboardDiskStore::AddContentFileEntry(StoredEntry entry, std::wstring_view ext, const std::vector<uint8_t>& fileBytes, size_t limit, std::wstring& outId,
                                             bool& outDeduped, std::vector<std::wstring>& outTrimmedIds)
{
    if (!entry.hash.empty()) {
        for (const StoredEntry& existing : index_.entries) {
            if (existing.hash == entry.hash && FileSizeOnDisk(EntryPath(existing.dataFile))) {
                StoredEntry copy = existing;
                copy.timestampFileTime = entry.timestampFileTime;
                UpsertEntry(index_.entries, std::move(copy), &outId);
                outDeduped = true;
                return SaveIndex();
            }
        }
    }

    std::error_code ec;
    std::filesystem::create_directories(dir_, ec);
    entry.id = NewEntryId();
    entry.dataFile = entry.id + std::wstring(ext);

    const std::wstring path = EntryPath(entry.dataFile);
    if (!WriteBinaryFileAtomic(path, fileBytes))
        return false;
    entry.dataBytes = FileSizeOnDisk(path).value_or(fileBytes.size());

    outId = entry.id;
    index_.entries.insert(index_.entries.begin(), std::move(entry));
    const auto dropped = TrimEntriesToLimit(index_.entries, limit);
    if (!SaveIndex()) {
        index_.entries.erase(index_.entries.begin());
        DeleteEntryFile(outId + std::wstring(ext));
        outId.clear();
        return false;
    }
    for (const StoredEntry& d : dropped) {
        outTrimmedIds.push_back(d.id);
        DeleteEntryFile(d.dataFile);
    }
    return true;
}

bool ClipboardDiskStore::AddText(std::wstring_view fullText, int64_t timestamp, size_t limit, std::wstring& outId, bool& outDeduped,
                                 std::vector<std::wstring>& outTrimmedIds)
{
    outId.clear();
    outDeduped = false;
    outTrimmedIds.clear();
    if (fullText.empty() || dir_.empty())
        return false;

    const std::string utf8 = WideToUtf8(fullText);
    StoredEntry entry;
    entry.timestampFileTime = timestamp;
    entry.kind = ItemKind::Text;
    entry.hash = HashContentSha256(ItemKind::Text, utf8.data(), utf8.size());
    entry.textPreview = ClipTextPreview(fullText);
    std::vector<uint8_t> bytes(utf8.begin(), utf8.end());
    return AddContentFileEntry(std::move(entry), L".txt", bytes, limit, outId, outDeduped, outTrimmedIds);
}

bool ClipboardDiskStore::AddPng(std::vector<uint8_t> pngBytes, int width, int height, int64_t timestamp, size_t limit, std::wstring& outId, bool& outDeduped,
                                std::vector<std::wstring>& outTrimmedIds)
{
    outId.clear();
    outDeduped = false;
    outTrimmedIds.clear();
    if (pngBytes.empty() || pngBytes.size() > kMaxImageBytes || dir_.empty())
        return false;

    StoredEntry entry;
    entry.timestampFileTime = timestamp;
    entry.kind = ItemKind::Image;
    entry.hash = HashContentSha256(ItemKind::Image, pngBytes.data(), pngBytes.size());
    entry.imageWidth = width;
    entry.imageHeight = height;
    return AddContentFileEntry(std::move(entry), L".png", pngBytes, limit, outId, outDeduped, outTrimmedIds);
}

bool ClipboardDiskStore::AddFiles(std::vector<std::wstring> paths, int64_t timestamp, size_t limit, std::wstring& outId, bool& outDeduped,
                                  std::vector<std::wstring>& outTrimmedIds)
{
    outId.clear();
    outDeduped = false;
    outTrimmedIds.clear();
    std::erase_if(paths, [](const std::wstring& p) { return p.empty(); });
    if (paths.empty() || dir_.empty())
        return false;

    StoredEntry entry;
    entry.id = NewEntryId();
    entry.timestampFileTime = timestamp;
    entry.kind = ItemKind::Files;
    entry.hash = HashFilesSha256(paths);
    entry.files = std::move(paths);

    std::wstring resolvedId;
    outDeduped = UpsertEntry(index_.entries, std::move(entry), &resolvedId);
    outId = resolvedId;
    std::vector<StoredEntry> dropped;
    if (!outDeduped)
        dropped = TrimEntriesToLimit(index_.entries, limit);
    if (!SaveIndex())
        return false;
    for (const StoredEntry& d : dropped) {
        outTrimmedIds.push_back(d.id);
        DeleteEntryFile(d.dataFile);
    }
    return true;
}

bool ClipboardDiskStore::TouchToTop(const std::wstring& id, int64_t timestamp)
{
    for (size_t i = 0; i < index_.entries.size(); ++i) {
        if (index_.entries[i].id == id) {
            index_.entries[i].timestampFileTime = timestamp;
            if (i != 0)
                std::rotate(index_.entries.begin(), index_.entries.begin() + static_cast<ptrdiff_t>(i), index_.entries.begin() + static_cast<ptrdiff_t>(i + 1));
            return SaveIndex();
        }
    }
    return false;
}

bool ClipboardDiskStore::Remove(const std::wstring& id)
{
    for (size_t i = 0; i < index_.entries.size(); ++i) {
        if (index_.entries[i].id == id) {
            const std::wstring file = index_.entries[i].dataFile;
            index_.entries.erase(index_.entries.begin() + static_cast<ptrdiff_t>(i));
            const bool saved = SaveIndex();
            DeleteEntryFile(file);
            return saved;
        }
    }
    return false;
}

void ClipboardDiskStore::Clear()
{
    for (const StoredEntry& e : index_.entries)
        DeleteEntryFile(e.dataFile);
    index_.entries.clear();
    if (!dir_.empty()) {
        DeleteFileW(IndexPath().c_str());
        std::error_code ec;
        for (const auto& item : std::filesystem::directory_iterator(dir_, ec)) {
            if (ec || !item.is_regular_file(ec))
                continue;
            const std::wstring name = item.path().filename().wstring();
            if (name.ends_with(L".tmp") || IsSafeEntryFileName(name))
                DeleteFileW(item.path().c_str());
        }
    }
    totalBytes_ = 0;
}

bool ClipboardDiskStore::SetLimit(size_t limit, std::vector<std::wstring>& outTrimmedIds)
{
    outTrimmedIds.clear();
    const auto dropped = TrimEntriesToLimit(index_.entries, limit);
    if (dropped.empty())
        return false;
    const bool saved = SaveIndex();
    for (const StoredEntry& d : dropped) {
        outTrimmedIds.push_back(d.id);
        DeleteEntryFile(d.dataFile);
    }
    return saved;
}

const StoredEntry* ClipboardDiskStore::Find(const std::wstring& id) const
{
    for (const StoredEntry& e : index_.entries) {
        if (e.id == id)
            return &e;
    }
    return nullptr;
}

bool ClipboardDiskStore::ReadEntryText(const std::wstring& id, std::wstring& outText) const
{
    outText.clear();
    const StoredEntry* entry = Find(id);
    if (!entry || entry->kind != ItemKind::Text || entry->dataFile.empty())
        return false;
    std::vector<uint8_t> raw;
    if (!ReadBinaryFile(EntryPath(entry->dataFile), 64u * 1024u * 1024u, raw))
        return false;
    outText = Utf8ToWide(std::string_view(reinterpret_cast<const char*>(raw.data()), raw.size()));
    return !outText.empty();
}

bool ClipboardDiskStore::ReadEntryPng(const std::wstring& id, std::vector<uint8_t>& outBytes) const
{
    outBytes.clear();
    const StoredEntry* entry = Find(id);
    if (!entry || entry->kind != ItemKind::Image || entry->dataFile.empty())
        return false;
    return ReadBinaryFile(EntryPath(entry->dataFile), kMaxImageBytes, outBytes);
}

} // namespace atrium::clipboard
