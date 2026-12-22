// Shelf persistence (%LOCALAPPDATA%\Atrium\shelf.json): atomic temp+rename via WriteTextFile,
// deduplicated newest-first items, and missing-file flagging without dropping entries.
#include "shell/shelf_store.h"

#include "log.h"
#include "settings.h"
#include "shell/jump_list.h"
#include "win32_path.h"

#include <windows.h>

#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>

#include <algorithm>
#include <charconv>
#include <cwctype>
#include <filesystem>
#include <ranges>
#include <unordered_set>

namespace json = winrt::Windows::Data::Json;

namespace atrium::shelf {

namespace {

int64_t NowFileTime()
{
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    return static_cast<int64_t>((static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime);
}

bool IsExtendedPath(std::wstring_view path) { return path.starts_with(L"\\\\?\\") || path.starts_with(L"\\\\.\\"); }

bool IsRootSlash(std::wstring_view path)
{
    if (path.size() == 1)
        return path[0] == L'\\' || path[0] == L'/';
    if (path.size() == 2)
        return path[0] == L'\\' && path[1] == L'\\';
    if (path.size() == 3)
        return std::iswalpha(static_cast<wint_t>(path[0])) != 0 && path[1] == L':' && (path[2] == L'\\' || path[2] == L'/');
    if (path.size() == 7 && IsExtendedPath(path))
        return std::iswalpha(static_cast<wint_t>(path[4])) != 0 && path[5] == L':' && path[6] == L'\\';
    return false;
}

std::wstring DedupeKey(std::wstring_view path) { return FoldCase(NormalizePath(path)); }

void DedupeAndSortNewestFirst(std::vector<Item>& items)
{
    std::ranges::stable_sort(items, [](const Item& a, const Item& b) { return a.addedFileTime > b.addedFileTime; });
    std::unordered_set<std::wstring> seen;
    std::erase_if(items, [&](Item& item) {
        item.path = NormalizePath(item.path);
        if (item.path.empty())
            return true;
        return !seen.insert(FoldCase(item.path)).second;
    });
}

bool ParseInt64String(std::wstring_view text, int64_t& out)
{
    if (text.empty())
        return false;
    std::string ascii;
    ascii.reserve(text.size());
    for (wchar_t ch : text) {
        if (ch > 0x7F)
            return false;
        ascii.push_back(static_cast<char>(ch));
    }
    const char* begin = ascii.data();
    const char* end = begin + ascii.size();
    auto [ptr, ec] = std::from_chars(begin, end, out);
    return ec == std::errc{} && ptr == end;
}

bool ReadAddedTime(const json::JsonObject& obj, int64_t& out)
{
    out = 0;
    if (!obj.HasKey(L"added"))
        return true;
    const json::IJsonValue val = obj.GetNamedValue(L"added");
    if (val.ValueType() == json::JsonValueType::String)
        return ParseInt64String(std::wstring_view(val.GetString()), out);
    if (val.ValueType() == json::JsonValueType::Number) {
        out = static_cast<int64_t>(val.GetNumber());
        return true;
    }
    return false;
}

bool CheckPathMissing(const std::wstring& path)
{
    if (path.empty())
        return true;
    if (IsRemotePath(path))
        return false;
    return GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES;
}

} // namespace

std::wstring NormalizePath(std::wstring_view path)
{
    std::wstring out = IsExtendedPath(path) ? std::wstring(path) : TrimAsciiWhitespace(path);
    if (out.empty())
        return out;
    if (!IsExtendedPath(out)) {
        for (wchar_t& ch : out) {
            if (ch == L'/')
                ch = L'\\';
        }
    }
    while (!out.empty() && out.back() == L'\\' && !IsRootSlash(out))
        out.pop_back();
    return out;
}

bool AddEntry(std::vector<Item>& items, std::wstring_view path, int64_t addedFileTime)
{
    std::wstring normalized = NormalizePath(path);
    if (normalized.empty())
        return false;
    const std::wstring key = FoldCase(normalized);
    std::erase_if(items, [&](const Item& item) { return DedupeKey(item.path) == key; });
    items.insert(items.begin(), Item{std::move(normalized), addedFileTime, false});
    DedupeAndSortNewestFirst(items);
    return true;
}

bool RemoveEntry(std::vector<Item>& items, std::wstring_view path)
{
    const std::wstring key = DedupeKey(path);
    if (key.empty())
        return false;
    return std::erase_if(items, [&](const Item& item) { return DedupeKey(item.path) == key; }) > 0;
}

bool ParseJson(std::wstring_view text, std::vector<Item>& out)
{
    out.clear();
    json::JsonObject root{nullptr};
    if (text.empty() || !json::JsonObject::TryParse(text, root) || !root)
        return false;
    if (!root.HasKey(L"items") || root.GetNamedValue(L"items").ValueType() != json::JsonValueType::Array)
        return false;

    for (const auto& entry : root.GetNamedArray(L"items")) {
        if (entry.ValueType() != json::JsonValueType::Object)
            continue;
        const json::JsonObject obj = entry.GetObject();
        if (!obj.HasKey(L"path") || obj.GetNamedValue(L"path").ValueType() != json::JsonValueType::String)
            continue;
        std::wstring path = NormalizePath(std::wstring_view(obj.GetNamedString(L"path")));
        if (path.empty())
            continue;
        int64_t added = 0;
        ReadAddedTime(obj, added);
        out.push_back({std::move(path), added, false});
    }
    DedupeAndSortNewestFirst(out);
    return true;
}

std::wstring SerializeJson(std::span<const Item> items)
{
    json::JsonObject root;
    root.SetNamedValue(L"version", json::JsonValue::CreateNumberValue(1));
    json::JsonArray arr;
    for (const Item& item : items) {
        const std::wstring normalized = NormalizePath(item.path);
        if (normalized.empty())
            continue;
        json::JsonObject obj;
        obj.SetNamedValue(L"path", json::JsonValue::CreateStringValue(normalized));
        obj.SetNamedValue(L"added", json::JsonValue::CreateStringValue(std::to_wstring(item.addedFileTime)));
        arr.Append(obj);
    }
    root.SetNamedValue(L"items", arr);
    return std::wstring(root.Stringify());
}

std::wstring DefaultPath()
{
    const std::wstring dir = DataDirectory();
    return dir.empty() ? std::wstring(L"shelf.json") : (dir + L"\\shelf.json");
}

Store::Store(std::wstring filePath) : filePath_(filePath.empty() ? DefaultPath() : std::move(filePath)) {}

bool Store::Load()
{
    items_.clear();
    if (filePath_.empty())
        return false;
    if (GetFileAttributesW(filePath_.c_str()) == INVALID_FILE_ATTRIBUTES) {
        const DWORD err = GetLastError();
        return err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND;
    }
    const std::wstring text = ReadTextFile(filePath_);
    if (text.empty())
        return true;
    if (!ParseJson(text, items_)) {
        Log(L"shelf: %s is not valid JSON, ignoring saved items", filePath_.c_str());
        items_.clear();
        return false;
    }
    RefreshMissing();
    return true;
}

bool Store::Save() const
{
    if (filePath_.empty())
        return false;
    std::error_code ec;
    const std::filesystem::path parent = std::filesystem::path(filePath_).parent_path();
    if (!parent.empty())
        std::filesystem::create_directories(parent, ec);
    if (!WriteTextFile(filePath_, SerializeJson(items_))) {
        Log(L"shelf: could not save %s (%lu)", filePath_.c_str(), GetLastError());
        return false;
    }
    return true;
}

void Store::RefreshMissing()
{
    for (Item& item : items_)
        item.missing = CheckPathMissing(item.path);
}

bool Store::Add(std::wstring_view path, int64_t addedFileTime)
{
    const int64_t ts = addedFileTime > 0 ? addedFileTime : NowFileTime();
    if (!AddEntry(items_, path, ts))
        return false;
    RefreshMissing();
    return Save();
}

bool Store::AddBatch(std::span<const std::wstring> paths, int64_t addedFileTime)
{
    const int64_t ts = addedFileTime > 0 ? addedFileTime : NowFileTime();
    bool addedAny = false;
    for (const std::wstring& path : paths | std::views::reverse)
        addedAny |= AddEntry(items_, path, ts);
    if (!addedAny)
        return false;
    RefreshMissing();
    return Save();
}

bool Store::Remove(std::wstring_view path)
{
    if (!RemoveEntry(items_, path))
        return false;
    return Save();
}

bool Store::Clear()
{
    items_.clear();
    return Save();
}

} // namespace atrium::shelf
