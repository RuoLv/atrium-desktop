// Spotlight's result model: catalog matching, file conversion, section assembly and selection.
#include "ui/spotlight_results.h"

#include "localization.h"
#include "shell/system_search.h"

#include <algorithm>
#include <cmath>
#include <string_view>
#include <utility>

namespace atrium::spotlight {

namespace {

bool StartsWith(const std::wstring& name, const std::wstring& query)
{
    return !query.empty() && CompareStringEx(LOCALE_NAME_USER_DEFAULT, NORM_IGNORECASE, name.data(), int(std::min(name.size(), query.size())), query.data(),
                                             int(query.size()), nullptr, nullptr, 0) == CSTR_EQUAL;
}

// A path's name and the folder it is in.
std::pair<std::wstring, std::wstring> SplitPath(const std::wstring& path)
{
    const size_t slash = path.find_last_of(L'\\');
    if (slash == std::wstring::npos)
        return {path, {}};
    return {path.substr(slash + 1), path.substr(0, slash == 2 ? 3 : slash)}; // "C:\\" keeps its slash
}

std::wstring KeyOf(std::span<const Result> results, std::span<const Row> rows, int row)
{
    if (row < 0 || row >= int(rows.size()) || rows[size_t(row)].header)
        return {};
    const Result& r = results[size_t(rows[size_t(row)].result)];
    return r.path.empty() ? r.app.id : r.path;
}

int PickSelection(std::span<const Result> results, std::span<const Row> rows, const std::wstring& wasKey)
{
    // The row that was picked stays picked; else the first result.
    for (int i = 0; i < int(rows.size()) && !wasKey.empty(); ++i)
        if (KeyOf(results, rows, i) == wasKey)
            return i;
    for (int i = 0; i < int(rows.size()); ++i)
        if (!rows[size_t(i)].header)
            return i;
    return -1;
}

// The answer first, as the calculator's on macOS: what was typed worked out.
void AddAnswers(std::vector<Result>& results, std::vector<Row>& rows, const std::wstring& query, std::span<const quick::Answer> answers)
{
    for (const quick::Answer& a : answers) {
        if (rows.empty())
            rows.push_back({true, Tr(quick::Calculate(query) ? L"Calculator" : L"Conversion"), {}, -1, 0});
        results.push_back({Kind::Answer, a.value, a.formula, {}, {}});
        rows.push_back({false, {}, {}, int(results.size()) - 1, 0});
    }
}

// The top hit: the best app, else a setting or a file or folder named as typed (the index's best).
const Result* TopHit(const std::wstring& query, const std::vector<const Result*>& apps, const std::vector<const Result*>& settings,
                     std::span<const Result> files, bool hasAnswers)
{
    if (!apps.empty())
        return apps.front();
    if (!settings.empty() && StartsWith(settings.front()->title, query))
        return settings.front();
    if (hasAnswers)
        return nullptr; // no file was asked for
    const auto named = std::ranges::find_if(files, [&](const Result& r) { return StartsWith(r.title, query); });
    return named == files.end() ? nullptr : &*named;
}

void AddSection(std::vector<Result>& results, std::vector<Row>& rows, Scope scope, uint8_t expandedMask, const wchar_t* title, uint8_t section,
                const std::vector<const Result*>& list, size_t max, const Result* top, bool moreBeyondLoaded)
{
    size_t avail = 0;
    for (const Result* r : list)
        if (r != top)
            ++avail;
    if (avail == 0)
        return;
    const bool expandable = scope == Scope::All && section != 0 && avail > max;
    const bool expanded = expandable && ((expandedMask & (1u << section)) != 0);
    const size_t limit = expanded ? avail : max;
    Row header{true, Tr(title), {}, -1, expandable ? section : uint8_t(0)};
    if (expandable) {
        const std::wstring countStr = FormatCount(avail);
        header.actionText = expanded         ? Tr(L"Show less") :
                            moreBeyondLoaded ? TrFormat(L"Show more (%s)", countStr.c_str()) :
                                               TrFormat(L"Show all (%s)", countStr.c_str());
    }
    rows.push_back(std::move(header));
    size_t n = 0;
    for (const Result* r : list) {
        if (r == top)
            continue;
        if (n++ >= limit)
            break;
        results.push_back(*r);
        rows.push_back({false, {}, {}, int(results.size()) - 1, 0});
    }
}

void AddFileActions(std::vector<Result>& results, std::vector<Row>& rows, bool onlyWsl, uint64_t fileTotal, bool filesEmpty, bool filesReady,
                    bool moreFilesBeyondLoaded, FileHint hint)
{
    if (!onlyWsl) {
        std::wstring showAllLabel = Tr(L"Search in File Explorer");
        if (moreFilesBeyondLoaded) {
            const std::wstring countStr = FormatCount(fileTotal);
            showAllLabel = TrFormat(L"Search in File Explorer (%s total)", countStr.c_str());
        }
        results.push_back({Kind::ShowAll, std::move(showAllLabel), {}, {}, {}});
        rows.push_back({false, {}, {}, int(results.size()) - 1, 0});
        // Only the user's folders were searched: where every drive's files are turned on.
        if (hint == FileHint::EnableEnhanced) {
            results.push_back({Kind::Enhance, Tr(L"Turn on enhanced search in Settings to search every drive"), {}, {}, {}});
            rows.push_back({false, {}, {}, int(results.size()) - 1, 0});
        }
    } else if (hint == FileHint::WslMissing) {
        rows.push_back({true, Tr(L"WSL is not installed"), {}, -1, 0});
    } else if (hint == FileHint::EnableWsl) {
        results.push_back({Kind::Enhance, Tr(L"Turn on WSL search in Settings"), {}, {}, {}});
        rows.push_back({false, {}, {}, int(results.size()) - 1, 0});
    } else if (filesEmpty) {
        const wchar_t* label = filesReady ? Tr(L"No WSL matches. Check that a distribution is running.") : Tr(L"Searching WSL…");
        rows.push_back({true, label, {}, -1, 0});
    }
}

} // namespace

std::wstring FormatCount(uint64_t n)
{
    std::wstring s = std::to_wstring(n);
    for (int i = int(s.size()) - 3; i > 0; i -= 3)
        s.insert(size_t(i), 1, L',');
    return s;
}

void Results::SetQuery(std::wstring query, Scope scope, std::span<const CatalogApp> catalog, const Context& context, Source source)
{
    query_ = std::move(query);
    scope_ = scope;
    source_ = source;
    files_.clear();
    filesReady_ = false;
    fileTotal_ = 0;
    expanded_ = 0;
    sel_ = -1;
    MatchApps(catalog);
    Rebuild(context);
}

void Results::RefreshCatalog(std::span<const CatalogApp> catalog, const Context& context)
{
    MatchApps(catalog);
    Rebuild(context);
}

void Results::SetFiles(std::vector<filesearch::Result> found, uint64_t total, const FolderNamer& namer, const Context& context)
{
    files_.clear();
    files_.reserve(found.size());
    filesReady_ = true;
    fileTotal_ = total;
    for (filesearch::Result& f : found) {
        auto [name, folder] = SplitPath(f.path);
        files_.push_back({f.folder ? Kind::Folder : Kind::File, std::move(name), namer(folder), {}, std::move(f.path)});
    }
    Rebuild(context);
}

void Results::ToggleSection(uint8_t section, const Context& context)
{
    if (section == 0)
        return;
    expanded_ ^= uint8_t(1u << section);
    Rebuild(context);
}

bool Results::WantsFiles() const { return !query_.empty() && ((scope_ == Scope::All && answers_.empty()) || scope_ == Scope::Files); }

Source Results::EffectiveSource() const
{
    if (filesearch::IsWslQuery(query_))
        return Source::Wsl;
    return scope_ == Scope::Files ? source_ : Source::All;
}

bool Results::OnlyWsl() const { return (scope_ == Scope::Files || scope_ == Scope::All) && EffectiveSource() == Source::Wsl; }

std::wstring Results::RowKey(int row) const { return KeyOf(results_, rows_, row); }

void Results::Select(int row)
{
    if (row < 0 || row >= int(rows_.size()) || rows_[size_t(row)].header)
        return;
    sel_ = row;
}

int Results::MoveTarget(int delta) const
{
    if (delta == 0 || rows_.empty())
        return -1;
    const int step = delta > 0 ? 1 : -1;
    int remaining = std::abs(delta);
    int target = -1;
    for (int i = sel_ + step; i >= 0 && i < int(rows_.size()); i += step) {
        if (!rows_[size_t(i)].header) {
            target = i;
            if (--remaining == 0)
                break;
        }
    }
    return target;
}

size_t Results::ShownCount() const
{
    size_t shown = 0;
    for (const Result& r : results_)
        if (r.kind != Kind::ShowAll && r.kind != Kind::Enhance)
            ++shown;
    return shown;
}

void Results::MatchApps(std::span<const CatalogApp> catalog)
{
    apps_.clear();
    if (OnlyWsl()) {
        answers_.clear();
        return;
    }
    answers_ = scope_ == Scope::All ? quick::Answers(query_) : std::vector<quick::Answer>{};
    // With nothing typed, the apps or the settings asked for are all listed, by name.
    const bool listAll = query_.empty() && (scope_ == Scope::Apps || scope_ == Scope::Settings);
    if (query_.empty() && !listAll)
        return;
    const AppCatalog::PreparedQuery q = AppCatalog::PrepareQuery(query_);
    std::vector<CatalogApp> found;
    for (const CatalogApp& a : catalog)
        if (listAll ? a.searchOnly == (scope_ == Scope::Settings) : AppCatalog::MatchesPrepared(a, q))
            found.push_back(a);
    if (listAll)
        std::ranges::sort(found, [](const CatalogApp& a, const CatalogApp& b) {
            return CompareStringEx(LOCALE_NAME_USER_DEFAULT, LINGUISTIC_IGNORECASE, a.name.c_str(), -1, b.name.c_str(), -1, nullptr, nullptr, 0) ==
                   CSTR_LESS_THAN;
        });
    std::ranges::stable_partition(found, [&](const CatalogApp& a) { return StartsWith(a.name, query_); });
    DeduplicateSystemSearchResults(found);
    apps_.reserve(found.size());
    for (CatalogApp& a : found)
        apps_.push_back({a.searchOnly ? Kind::Setting : Kind::App, a.name, {}, std::move(a), {}});
}

void Results::Rebuild(const Context& context)
{
    const std::wstring wasKey = RowKey(sel_);
    results_.clear();
    rows_.clear();
    sel_ = -1;
    if (query_.empty() && apps_.empty())
        return;
    std::vector<const Result*> apps, settings, folders, files;
    for (const Result& r : apps_)
        if ((r.kind == Kind::Setting ? Scope::Settings : Scope::Apps) == scope_ || scope_ == Scope::All)
            (r.kind == Kind::Setting ? settings : apps).push_back(&r);
    if ((scope_ == Scope::All && answers_.empty()) || scope_ == Scope::Files) // a sum or a conversion is not a name
        for (const Result& r : files_)
            (r.kind == Kind::Folder ? folders : files).push_back(&r);
    AddAnswers(results_, rows_, query_, answers_);
    const bool all = scope_ == Scope::All;
    const bool moreFilesBeyondLoaded = fileTotal_ > files_.size();
    const Result* top = all ? TopHit(query_, apps, settings, files_, !answers_.empty()) : nullptr;
    if (top) {
        rows_.push_back({true, Tr(L"Top Hit"), {}, -1, 0});
        results_.push_back(*top);
        rows_.push_back({false, {}, {}, int(results_.size()) - 1, 0});
    }
    AddSection(results_, rows_, scope_, expanded_, L"Applications", kSecApps, apps, all ? kMaxApps : kScopedApps, top, false);
    AddSection(results_, rows_, scope_, expanded_, L"System Settings", kSecSettings, settings, all ? kMaxSettings : kScopedSettings, top, false);
    AddSection(results_, rows_, scope_, expanded_, L"Folders", kSecFolders, folders, all ? kMaxFolders : kScopedFolders, top, moreFilesBeyondLoaded);
    AddSection(results_, rows_, scope_, expanded_, L"Documents", kSecFiles, files, all ? kMaxFiles : kScopedFiles, top, moreFilesBeyondLoaded);
    // The rows that carry the file search on: only under files asked for by name.
    if (WantsFiles())
        AddFileActions(results_, rows_, OnlyWsl(), fileTotal_, files_.empty(), filesReady_, moreFilesBeyondLoaded, context.hint);
    sel_ = PickSelection(results_, rows_, wasKey);
}

} // namespace atrium::spotlight
