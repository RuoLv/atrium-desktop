// Icon packs: pack.json (or a loose folder of pictures) to app and Dock entry pictures.

#include "shell/icon_pack.h"

#include "shell/shell_icon.h"

#include <windows.h>
#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/base.h>

#include <algorithm>
#include <atomic>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>

namespace json = winrt::Windows::Data::Json;
namespace fs = std::filesystem;

namespace atrium {

namespace {

std::atomic<uint64_t> g_iconPackRevision{0};

constexpr size_t kIconPackMaxRelativePath = 260;
constexpr uint64_t kIconPackMaxManifestBytes = 1024 * 1024;

std::wstring Lower(std::wstring_view text)
{
    std::wstring out(text);
    if (!out.empty())
        CharLowerBuffW(out.data(), DWORD(out.size()));
    return out;
}

bool IsSeparator(wchar_t ch) { return ch == L'\\' || ch == L'/'; }

bool HasSeparator(std::wstring_view text) { return std::ranges::any_of(text, IsSeparator); }

std::wstring FileNameOf(std::wstring_view path)
{
    const size_t at = path.find_last_of(L"\\/");
    return std::wstring(at == std::wstring_view::npos ? path : path.substr(at + 1));
}

std::wstring StemOf(std::wstring_view name)
{
    const size_t dot = name.find_last_of(L'.');
    if (dot == std::wstring_view::npos || dot == 0)
        return std::wstring(name);
    return std::wstring(name.substr(0, dot));
}

bool ReadUtf8File(const fs::path& path, std::wstring& out)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (bytes.size() >= 3 && static_cast<unsigned char>(bytes[0]) == 0xEF && static_cast<unsigned char>(bytes[1]) == 0xBB &&
        static_cast<unsigned char>(bytes[2]) == 0xBF)
        bytes.erase(0, 3);
    if (bytes.empty())
        return false;
    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), int(bytes.size()), nullptr, 0);
    if (length <= 0)
        return false;
    out.resize(size_t(length));
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), int(bytes.size()), out.data(), length) == length;
}

std::wstring JsonString(const json::JsonObject& object, const wchar_t* key)
{
    if (!object.HasKey(key))
        return {};
    const json::IJsonValue value = object.GetNamedValue(key);
    return value.ValueType() == json::JsonValueType::String ? std::wstring(value.GetString().c_str()) : std::wstring{};
}

// A single folder name under the Icons directory: no separator, drive, leading dot or "..".
bool IsSafePackId(std::wstring_view id)
{
    if (id.empty() || id.size() > 64 || id[0] == L'.')
        return false;
    return !std::ranges::any_of(id, [](wchar_t ch) { return ch < 0x20 || IsSeparator(ch) || ch == L':'; });
}

struct ManifestIcon {
    std::wstring file;
    std::vector<std::wstring> tokens;
};

std::vector<ManifestIcon> ParseManifestIcons(const json::JsonObject& root)
{
    std::vector<ManifestIcon> icons;
    if (!root.HasKey(L"icons") || root.GetNamedValue(L"icons").ValueType() != json::JsonValueType::Array)
        return icons;
    for (const auto& value : root.GetNamedArray(L"icons")) {
        if (value.ValueType() != json::JsonValueType::Object)
            continue;
        const json::JsonObject entry = value.GetObject();
        const std::wstring file = JsonString(entry, L"file");
        if (!IsIconPackImagePath(file) || !IsSafeIconPackRelativePath(file))
            continue;
        ManifestIcon icon;
        icon.file = file;
        if (entry.HasKey(L"apps")) {
            const json::IJsonValue apps = entry.GetNamedValue(L"apps");
            if (apps.ValueType() == json::JsonValueType::String)
                icon.tokens.emplace_back(apps.GetString().c_str());
            else if (apps.ValueType() == json::JsonValueType::Array)
                for (const auto& app : apps.GetArray())
                    if (app.ValueType() == json::JsonValueType::String)
                        icon.tokens.emplace_back(app.GetString().c_str());
        }
        if (icon.tokens.empty())
            icon.tokens.emplace_back(StemOf(FileNameOf(file)));
        icons.push_back(std::move(icon));
    }
    return icons;
}

std::vector<std::pair<IconPackSlot, std::wstring>> ParseManifestDock(const json::JsonObject& root)
{
    std::vector<std::pair<IconPackSlot, std::wstring>> dock;
    if (!root.HasKey(L"dock") || root.GetNamedValue(L"dock").ValueType() != json::JsonValueType::Object)
        return dock;
    for (const auto& [key, value] : root.GetNamedObject(L"dock")) {
        IconPackSlot slot;
        if (!ParseIconPackSlot(key, slot) || value.ValueType() != json::JsonValueType::String)
            continue;
        const std::wstring file = value.GetString().c_str();
        if (!IsIconPackImagePath(file) || !IsSafeIconPackRelativePath(file))
            continue;
        dock.emplace_back(slot, file);
    }
    return dock;
}

} // namespace

const wchar_t* IconPackSlotName(IconPackSlot slot)
{
    switch (slot) {
    case IconPackSlot::Start: return L"start";
    case IconPackSlot::Launchpad: return L"launchpad";
    case IconPackSlot::Spotlight: return L"spotlight";
    case IconPackSlot::Tray: return L"tray";
    case IconPackSlot::Notifications: return L"notifications";
    case IconPackSlot::Stacks: return L"stacks";
    }
    return L"";
}

bool ParseIconPackSlot(std::wstring_view name, IconPackSlot& slot)
{
    const std::wstring folded = FoldIconPackName(name);
    for (IconPackSlot candidate :
         {IconPackSlot::Start, IconPackSlot::Launchpad, IconPackSlot::Spotlight, IconPackSlot::Tray, IconPackSlot::Notifications, IconPackSlot::Stacks}) {
        if (folded == IconPackSlotName(candidate)) {
            slot = candidate;
            return true;
        }
    }
    return false;
}

bool IsIconPackImagePath(std::wstring_view path)
{
    const size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring_view::npos || dot + 1 >= path.size())
        return false;
    const std::wstring extension = FoldIconPackPath(path.substr(dot));
    return extension == L".png" || extension == L".ico" || extension == L".jpg" || extension == L".jpeg" || extension == L".webp" || extension == L".bmp" ||
           extension == L".gif" || extension == L".tif" || extension == L".tiff";
}

bool IsSafeIconPackRelativePath(std::wstring_view path)
{
    if (path.empty() || path.size() > kIconPackMaxRelativePath)
        return false;
    if (IsSeparator(path.front()))
        return false;
    for (wchar_t ch : path)
        if (ch < 0x20 || ch == L':')
            return false;
    size_t start = 0;
    while (start <= path.size()) {
        const size_t end = std::min(path.find_first_of(L"\\/", start), path.size());
        const std::wstring_view part = path.substr(start, end - start);
        if (part.empty() || part == L"." || part == L"..")
            return false;
        if (end == path.size())
            break;
        start = end + 1;
    }
    return true;
}

std::wstring FoldIconPackName(std::wstring_view text)
{
    std::wstring out;
    out.reserve(text.size());
    for (wchar_t ch : text)
        if (!iswspace(ch))
            out.push_back(ch);
    return Lower(out);
}

std::wstring FoldIconPackPath(std::wstring_view path)
{
    std::wstring out(path);
    std::ranges::replace(out, L'/', L'\\');
    return Lower(out);
}

std::wstring IconPackRoot(const std::wstring& dataDirectory) { return (fs::path(dataDirectory) / L"Icons").wstring(); }

std::shared_ptr<IconPack> IconPack::Load(const std::wstring& root, const std::wstring& id, std::wstring* error)
{
    if (error)
        error->clear();
    if (!IsSafePackId(id)) {
        if (error)
            *error = L"the icon pack name is not a plain folder name";
        return nullptr;
    }
    return LoadFrom((fs::path(root) / id).wstring(), id, error);
}

std::shared_ptr<IconPack> IconPack::LoadDirectory(const std::wstring& directory, std::wstring* error)
{
    if (error)
        error->clear();
    std::wstring id = fs::path(directory).filename().wstring();
    if (id.empty())
        id = L"pack";
    return LoadFrom(directory, std::move(id), error);
}

std::shared_ptr<IconPack> IconPack::LoadFrom(const std::wstring& directory, std::wstring id, std::wstring* error)
{
    std::wstring localError;
    auto pack = std::make_shared<IconPack>();
    pack->id_ = std::move(id);
    pack->root_ = directory;
    std::error_code ec;
    if (!fs::is_directory(directory, ec)) {
        localError = L"the icon pack folder is missing";
    } else {
        const fs::path manifest = fs::path(directory) / L"pack.json";
        bool ok = fs::is_regular_file(manifest, ec) ? pack->ReadManifest(manifest.wstring(), localError) : pack->ScanLoose(localError);
        if (ok && pack->appCount_ == 0 && pack->slots_.empty())
            localError = L"the pack holds no pictures";
        if (ok && localError.empty()) {
            if (pack->name_.empty())
                pack->name_ = pack->id_;
            pack->revision_ = ++g_iconPackRevision;
            return pack;
        }
    }
    if (error)
        *error = localError.empty() ? std::wstring(L"the icon pack cannot be loaded") : std::move(localError);
    return nullptr;
}

bool IconPack::ReadManifest(const std::wstring& path, std::wstring& error)
{
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    if (ec || size == 0) {
        error = L"pack.json cannot be read";
        return false;
    }
    if (size > kIconPackMaxManifestBytes) {
        error = L"pack.json is larger than 1 MiB";
        return false;
    }
    std::wstring text;
    if (!ReadUtf8File(path, text)) {
        error = L"pack.json is not UTF-8 text";
        return false;
    }
    json::JsonObject root{nullptr};
    try {
        root = json::JsonObject::Parse(text);
    } catch (const winrt::hresult_error&) {
        error = L"pack.json is not valid JSON";
        return false;
    }
    try {
        if (root.HasKey(L"schema") && root.GetNamedValue(L"schema").ValueType() == json::JsonValueType::Number &&
            root.GetNamedNumber(L"schema") > double(kIconPackSchema)) {
            error = L"pack.json is for a newer Atrium";
            return false;
        }
        name_ = JsonString(root, L"name");
        std::vector<std::pair<std::wstring, std::vector<std::wstring>>> pictures; // absolute path, match tokens
        for (const ManifestIcon& icon : ParseManifestIcons(root)) {
            const std::wstring absolute = (fs::path(root_) / icon.file).wstring();
            if (!fs::is_regular_file(absolute, ec))
                continue;
            if (!AddPicture(absolute, error))
                return false;
            if (!counted_.contains(FoldIconPackPath(absolute)))
                continue; // empty or too large: skipped like a missing picture
            pictures.emplace_back(absolute, icon.tokens);
        }
        for (const auto& [slot, file] : ParseManifestDock(root)) {
            const std::wstring absolute = (fs::path(root_) / file).wstring();
            if (!fs::is_regular_file(absolute, ec))
                continue;
            if (!AddPicture(absolute, error))
                return false;
            if (!counted_.contains(FoldIconPackPath(absolute)))
                continue;
            slotFiles_.insert(FoldIconPackPath(absolute));
            slots_.try_emplace(slot, absolute);
        }
        // Explicit mappings first: a token the manifest names is never taken by a loose picture.
        for (const auto& [absolute, tokens] : pictures) {
            const bool first = appFiles_.insert(FoldIconPackPath(absolute)).second;
            for (const auto& token : tokens)
                AddToken(token, absolute);
            if (first && appFiles_.size() > kIconPackMaxIcons) {
                error = L"the pack holds more than 400 app icons";
                return false;
            }
        }
        appCount_ = appFiles_.size();
    } catch (const winrt::hresult_error&) {
        error = L"pack.json is malformed";
        return false;
    }
    // Pictures the manifest did not name are still matched by their file name.
    return ScanLoose(error);
}

bool IconPack::ScanLoose(std::wstring& error)
{
    std::vector<std::wstring> files;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(root_, fs::directory_options::skip_permission_denied, ec), end; it != end; it.increment(ec)) {
        if (ec)
            break;
        if (it.depth() > 3) {
            it.disable_recursion_pending();
            continue;
        }
        if (!it->is_regular_file(ec))
            continue;
        const std::wstring path = it->path().wstring();
        if (IsIconPackImagePath(path))
            files.push_back(path);
    }
    std::ranges::sort(files, [](const std::wstring& a, const std::wstring& b) { return _wcsicmp(a.c_str(), b.c_str()) < 0; });
    for (const std::wstring& path : files) {
        const std::wstring relative = fs::relative(path, root_, ec).wstring();
        if (ec || relative.empty())
            continue;
        const std::wstring folded = FoldIconPackPath(path);
        if (!AddPicture(path, error))
            return false;
        if (!counted_.contains(folded))
            continue;
        const fs::path rel(relative);
        auto first = rel.begin();
        if (first != rel.end() && FoldIconPackName(first->wstring()) == L"dock") {
            IconPackSlot slot;
            if (ParseIconPackSlot(StemOf(rel.filename().wstring()), slot)) {
                slotFiles_.insert(folded);
                slots_.try_emplace(slot, path);
            }
            continue;
        }
        // Pictures the manifest already names keep their explicit match; unused ones are matched by name.
        if (appFiles_.contains(folded) || slotFiles_.contains(folded))
            continue;
        appFiles_.insert(folded);
        if (appFiles_.size() > kIconPackMaxIcons) {
            error = L"the pack holds more than 400 app icons";
            return false;
        }
        AddToken(StemOf(FileNameOf(path)), path);
    }
    appCount_ = appFiles_.size();
    return true;
}

bool IconPack::AddPicture(const std::wstring& file, std::wstring& error)
{
    const std::wstring folded = FoldIconPackPath(file);
    if (counted_.contains(folded))
        return true;
    std::error_code ec;
    const auto size = fs::file_size(file, ec);
    if (ec || size == 0 || size > kIconPackMaxImageBytes)
        return true; // skipped: an empty or oversized picture never becomes an icon
    if (totalBytes_ + size > kIconPackMaxTotalBytes) {
        error = L"the pack is larger than 64 MiB";
        return false;
    }
    counted_.insert(folded);
    totalBytes_ += size;
    return true;
}

void IconPack::AddToken(const std::wstring& token, const std::wstring& file)
{
    if (token.empty())
        return;
    if (const std::wstring name = FoldIconPackName(token); !name.empty()) {
        byToken_.try_emplace(L"n:" + name, file);
        byToken_.try_emplace(L"a:" + name, file);
    }
    const std::wstring base = FoldIconPackPath(FileNameOf(token));
    if (!base.empty()) {
        byToken_.try_emplace(L"f:" + base, file);
        byToken_.try_emplace(L"s:" + FoldIconPackPath(StemOf(base)), file);
    }
    if (HasSeparator(token))
        byToken_.try_emplace(L"p:" + FoldIconPackPath(token), file);
}

std::wstring IconPack::FileFor(const IconPackIdentity& identity) const
{
    auto lookup = [this](const std::wstring& key) -> std::wstring {
        if (key.size() <= 2)
            return {};
        const auto found = byToken_.find(key);
        return found == byToken_.end() ? std::wstring{} : found->second;
    };
    auto byPath = [&](const std::wstring& value) -> std::wstring {
        if (value.empty())
            return {};
        if (std::wstring file = lookup(L"p:" + FoldIconPackPath(value)); !file.empty())
            return file;
        const std::wstring base = FoldIconPackPath(FileNameOf(value));
        if (std::wstring file = lookup(L"f:" + base); !file.empty())
            return file;
        return lookup(L"s:" + FoldIconPackPath(StemOf(base)));
    };
    // AUMID (then its package family), the shortcut, the display name and, last, the executable: an
    // explicit identity beats a picture named after the browser a web app happens to run in.
    if (const std::wstring aumid = FoldIconPackName(identity.aumid); !aumid.empty()) {
        if (std::wstring file = lookup(L"a:" + aumid); !file.empty())
            return file;
        if (const size_t bang = aumid.find(L'!'); bang != std::wstring::npos)
            if (std::wstring file = lookup(L"a:" + aumid.substr(0, bang)); !file.empty())
                return file;
    }
    if (std::wstring file = byPath(identity.path); !file.empty())
        return file;
    if (const std::wstring name = FoldIconPackName(identity.name); !name.empty())
        if (std::wstring file = lookup(L"n:" + name); !file.empty())
            return file;
    return byPath(identity.exePath);
}

std::wstring IconPack::FileForSlot(IconPackSlot slot) const
{
    const auto found = slots_.find(slot);
    return found == slots_.end() ? std::wstring{} : found->second;
}

IconImage IconPack::Image(const std::wstring& file, int px)
{
    if (file.empty())
        return {};
    px = std::clamp(px, 8, 512);
    WIN32_FILE_ATTRIBUTE_DATA attributes{};
    if (!GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &attributes) || (attributes.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
        return {};
    const uint64_t bytes = (uint64_t(attributes.nFileSizeHigh) << 32) | attributes.nFileSizeLow;
    if (bytes == 0 || bytes > kIconPackMaxImageBytes)
        return {};
    // The file time says the picture was replaced; the size alone already catches most edits.
    const uint64_t written = (uint64_t(attributes.ftLastWriteTime.dwHighDateTime) << 32) | attributes.ftLastWriteTime.dwLowDateTime;
    const uint64_t stamp = written ^ (bytes * 0x9E3779B97F4A7C15ull);
    const CacheKey key{file, px};
    {
        std::lock_guard lock(cacheMutex_);
        if (const auto found = cache_.find(key); found != cache_.end() && found->second.stamp == stamp) {
            found->second.used = ++cacheUse_;
            return found->second.image;
        }
    }
    IconImage decoded;
    if (!LoadPictureIcon(file, px, decoded))
        return {};
    {
        std::lock_guard lock(cacheMutex_);
        if (const auto found = cache_.find(key); found != cache_.end()) {
            cacheBytes_ -= found->second.image.ByteSize();
            found->second = CacheEntry{std::move(decoded), ++cacheUse_, stamp};
        } else {
            cache_.emplace(key, CacheEntry{std::move(decoded), ++cacheUse_, stamp});
        }
        IconImage stored = cache_.at(key).image;
        cacheBytes_ += stored.ByteSize();
        while ((cacheBytes_ > kIconPackImageCacheBytes || cache_.size() > kIconPackImageCacheCount) && cache_.size() > 1) {
            auto victim = cache_.begin();
            for (auto it = cache_.begin(); it != cache_.end(); ++it)
                if (it->second.used < victim->second.used)
                    victim = it;
            cacheBytes_ -= victim->second.image.ByteSize();
            cache_.erase(victim);
        }
        return stored;
    }
}

} // namespace atrium
