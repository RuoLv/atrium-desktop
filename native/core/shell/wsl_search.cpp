#include "shell/wsl_snapshot.h"

#include "query.h"

#include <algorithm>

namespace atrium::filesearch {
namespace {

constexpr std::wstring_view kPrefix = L"wsl:";
constexpr std::wstring_view kShare = LR"(\\wsl.localhost\)";
constexpr std::wstring_view kLegacyShare = LR"(\\wsl$\)";

std::wstring SearchText(std::wstring_view text)
{
    if (index::StartsWithFolded(text, kPrefix))
        text.remove_prefix(kPrefix.size());
    while (!text.empty() && text.front() == L' ')
        text.remove_prefix(1);
    std::wstring term(text);
    if (index::StartsWithFolded(text, kLegacyShare))
        term.replace(0, kLegacyShare.size(), kShare);
    std::ranges::replace(term, L'/', L'\\');
    return term;
}

int NameRank(const Result& item, std::wstring_view term)
{
    const auto leaf = std::wstring_view(item.path).substr(item.path.find_last_of(L'\\') + 1);
    if (!index::StartsWithFolded(leaf, term))
        return 0;
    return leaf.size() == term.size() ? 2 : 1;
}

// Service scores are private to the indexer. Keep both ranked lists in order,
// preferring a direct name match and alternating ties so neither source disappears.
void Merge(std::vector<Result>& local, std::vector<Result>& linuxItems, std::wstring_view term, size_t limit, bool newest)
{
    if (local.empty()) {
        local = std::move(linuxItems);
        return;
    }
    std::vector<Result> merged;
    merged.reserve(std::min(limit, local.size() + linuxItems.size()));
    size_t i = 0, j = 0;
    while (merged.size() < limit && (i < local.size() || j < linuxItems.size())) {
        bool takeLocal = j == linuxItems.size();
        if (i < local.size() && j < linuxItems.size()) {
            const int order = newest ? CompareFileTime(&local[i].modified, &linuxItems[j].modified) : NameRank(local[i], term) - NameRank(linuxItems[j], term);
            takeLocal = order > 0 || (order == 0 && i <= j);
        }
        merged.push_back(takeLocal ? std::move(local[i++]) : std::move(linuxItems[j++]));
    }
    local = std::move(merged);
}

} // namespace

bool IsWslPath(std::wstring_view path) { return index::StartsWithFolded(path, kShare) || index::StartsWithFolded(path, kLegacyShare); }

bool IsWslQuery(std::wstring_view text) { return index::StartsWithFolded(text, kPrefix) || IsWslPath(text); }

void wsl::AddResults(const Snapshot& homes, std::wstring_view text, size_t limit, bool newest, std::vector<Result>& results, uint64_t& total)
{
    if (homes.empty())
        return;
    const std::wstring term = SearchText(text);
    if (term.empty()) {
        // A bare "wsl:" is an entry point into each running user's home.
        total = homes.size();
        for (const auto& home : homes) {
            if (results.size() == limit)
                break;
            results.push_back({home.RootPath(), true});
        }
        return;
    }

    std::vector<const index::VolumeStore*> stores;
    for (const auto& home : homes)
        stores.push_back(&home);
    index::QueryContext ctx;
    ctx.maxResults = limit;
    ctx.enforcePrivacy = false; // Snapshot contains only the caller's own Linux homes.
    ctx.sortMode = newest ? index::QuerySortMode::NewestFirst : index::QuerySortMode::Relevance;
    auto matches = index::ExecuteQuery(stores, index::ParseQuery(term), ctx);
    total += matches.totalMatches;
    if (matches.items.empty())
        return;

    std::vector<Result> found;
    found.reserve(matches.items.size());
    for (auto& hit : matches.items) {
        const FILETIME modified{DWORD(hit.lastWrite), DWORD(hit.lastWrite >> 32)};
        found.push_back({std::move(hit.path), hit.folder, hit.size, modified});
    }
    Merge(results, found, index::FoldString(term), limit, newest);
}

} // namespace atrium::filesearch
