#include "query.h"

#include "pinyin_table.h"
#include "query_internal.h"

#include <windows.h>

#include <algorithm>
#include <array>

namespace atrium::index {

namespace {

constexpr std::array<std::wstring_view, 6> kBoostedSubfolders = {
    L"desktop", L"documents", L"downloads", L"pictures", L"music", L"videos",
};

constexpr std::array<std::string_view, 6> kBoostedSubfoldersUtf8 = {
    "desktop", "documents", "downloads", "pictures", "music", "videos",
};

constexpr std::array<std::wstring_view, 23> kNoiseSegments = {
    L"\\$recycle.bin",
    L"\\windows\\winsxs",
    L"\\windows\\installer",
    L"\\windows\\prefetch",
    L"\\windows\\servicing",
    L"\\windows\\softwaredistribution",
    L"\\windows\\system32\\driverstore",
    L"\\program files\\windowsapps",
    L"\\programdata\\microsoft\\search",
    L"\\appdata\\local\\temp",
    L"\\appdata\\local\\crashdumps",
    L"\\appdata\\roaming\\microsoft\\windows\\recent",
    L"\\node_modules",
    L"\\.git",
    L"\\pnpm-store",
    L"\\.pnpm-store",
    L"\\site-packages",
    L"\\__pycache__",
    L"\\.venv",
    L"\\venv",
    L"\\xwechat_files",
    L"\\.doubao",
    L"\\.workbuddy",
};

constexpr std::array<std::string_view, 12> kSingleSegmentNoiseFoldersUtf8 = {
    "$recycle.bin", "node_modules", ".git", "pnpm-store",    ".pnpm-store", "site-packages",
    "__pycache__",  ".venv",        "venv", "xwechat_files", ".doubao",     ".workbuddy",
};

constexpr std::array<std::string_view, 12> kMultiSegmentNoiseLeafFoldersUtf8 = {
    "winsxs", "installer", "prefetch", "servicing", "softwaredistribution", "driverstore", "windowsapps", "temp", "crashdumps", "recent", "aha", "search",
};

uint64_t CurrentUtcFileTime()
{
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

std::wstring TrimTrailingSlashFolded(std::wstring_view path)
{
    std::wstring folded = FoldString(path);
    while (!folded.empty() && (folded.back() == L'\\' || folded.back() == L'/'))
        folded.pop_back();
    return folded;
}

bool ContainsPathSegment(std::wstring_view foldedPath, std::wstring_view segment)
{
    size_t pos = foldedPath.find(segment);
    while (pos != std::wstring_view::npos) {
        const size_t end = pos + segment.size();
        if (end == foldedPath.size() || foldedPath[end] == L'\\')
            return true;
        pos = foldedPath.find(segment, pos + 1);
    }
    return false;
}

bool IsUnderPrefix(std::wstring_view foldedPath, std::wstring_view foldedPrefix)
{
    if (foldedPrefix.empty() || !foldedPath.starts_with(foldedPrefix))
        return false;
    return foldedPath.size() == foldedPrefix.size() || foldedPath[foldedPrefix.size()] == L'\\';
}

std::vector<std::wstring> TokenizeRawQuery(std::wstring_view raw)
{
    std::vector<std::wstring> tokens;
    size_t i = 0;
    while (i < raw.size()) {
        while (i < raw.size() && (raw[i] == L' ' || raw[i] == L'\t' || raw[i] == L'\r' || raw[i] == L'\n'))
            ++i;
        if (i >= raw.size())
            break;
        std::wstring token;
        bool inQuotes = false;
        while (i < raw.size()) {
            const wchar_t c = raw[i];
            if (c == L'"') {
                inQuotes = !inQuotes;
                ++i;
                continue;
            }
            if (!inQuotes && (c == L' ' || c == L'\t' || c == L'\r' || c == L'\n'))
                break;
            token.push_back(c);
            ++i;
        }
        if (!token.empty())
            tokens.push_back(std::move(token));
    }
    return tokens;
}

void ParseExtTerm(std::wstring_view body, bool negated, ParsedQuery& out)
{
    QueryTerm term;
    term.negated = negated;
    term.isExt = true;
    size_t start = 0;
    while (start <= body.size()) {
        const size_t sep = body.find_first_of(L";,", start);
        std::wstring_view part = (sep == std::wstring_view::npos) ? body.substr(start) : body.substr(start, sep - start);
        while (!part.empty() && part.front() == L'.')
            part.remove_prefix(1);
        if (!part.empty()) {
            std::wstring folded = FoldString(part);
            std::string utf8 = EncodeUtf8(folded);
            term.extensions.push_back(std::move(folded));
            term.extensionsUtf8.push_back(std::move(utf8));
        }
        if (sep == std::wstring_view::npos)
            break;
        start = sep + 1;
    }
    if (!term.extensions.empty())
        out.terms.push_back(std::move(term));
}

void AddTextTerm(std::wstring_view body, bool negated, ParsedQuery& out, TermKindScope kindScope = TermKindScope::Any)
{
    if (body.empty())
        return;
    QueryTerm term;
    term.folded = FoldString(body);
    term.foldedUtf8 = EncodeUtf8(term.folded);
    term.isAscii = IsAsciiWide(term.folded);
    term.negated = negated;
    term.kindScope = kindScope;
    term.matchPath = term.folded.find(L'\\') != std::wstring::npos;
    term.hasWildcard = term.folded.find_first_of(L"*?") != std::wstring::npos;

    // Lower simple "*.<literal>" globs directly to the O(1) extension fast path.
    if (!term.matchPath && kindScope != TermKindScope::FoldersOnly && term.folded.size() >= 3 && term.folded[0] == L'*' && term.folded[1] == L'.') {
        const std::wstring_view ext = std::wstring_view(term.folded).substr(2);
        const std::string extUtf8 = EncodeUtf8(ext);
        if (extUtf8.size() <= 255 && ext.find_first_of(L"*?.") == std::wstring_view::npos) {
            term.isExt = true;
            term.hasWildcard = false;
            term.extensions.emplace_back(ext);
            term.extensionsUtf8.push_back(extUtf8);
            term.folded.clear();
            term.foldedUtf8.clear();
            out.terms.push_back(std::move(term));
            return;
        }
    }

    if (term.matchPath)
        out.hasPathTerms = true;
    term.allowPinyin = !negated && !term.matchPath && !term.hasWildcard && !term.isExt && IsPinyinSearchTerm(term.folded);
    out.terms.push_back(std::move(term));
}

bool QueryRequestsBuildExt(const ParsedQuery& query)
{
    for (const QueryTerm& t : query.terms) {
        if (t.negated)
            continue;
        if (t.isExt) {
            for (const std::string& ext : t.extensionsUtf8) {
                if (IsBuildIntermediateExtensionUtf8(ext))
                    return true;
            }
        } else if (!t.matchPath) {
            const size_t dot = t.foldedUtf8.rfind('.');
            if (dot != std::string::npos && dot + 1 < t.foldedUtf8.size()) {
                if (IsBuildIntermediateExtensionUtf8(std::string_view(t.foldedUtf8).substr(dot + 1)))
                    return true;
            }
        }
    }
    return false;
}

bool HasAnyDotSegment(std::wstring_view foldedDir)
{
    size_t pos = foldedDir.find(L'\\');
    while (pos != std::wstring_view::npos && pos + 1 < foldedDir.size()) {
        if (foldedDir[pos + 1] == L'.')
            return true;
        pos = foldedDir.find(L'\\', pos + 1);
    }
    return false;
}

bool ContainsFeishuAha(std::wstring_view foldedPath) { return ContainsPathSegment(foldedPath, L"\\feishu") && ContainsPathSegment(foldedPath, L"\\aha"); }

bool QueryRequestsExtension(const ParsedQuery& query, std::string_view extFolded)
{
    for (const QueryTerm& t : query.terms) {
        if (t.negated)
            continue;
        if (t.isExt) {
            if (std::ranges::any_of(t.extensionsUtf8, [extFolded](const std::string& ext) { return ext == extFolded; }))
                return true;
        } else if (!t.matchPath) {
            const size_t dot = t.foldedUtf8.rfind('.');
            if (dot != std::string::npos && dot + 1 < t.foldedUtf8.size() && std::string_view(t.foldedUtf8).substr(dot + 1) == extFolded)
                return true;
        }
    }
    return false;
}

uint32_t ExtensionTermLenMask(const std::vector<std::string>& extensionsUtf8)
{
    uint32_t mask = 0;
    for (const std::string& ext : extensionsUtf8) {
        if (ext.empty() || ext.size() > 31)
            return 0;
        mask |= (1u << static_cast<uint32_t>(ext.size()));
    }
    return mask;
}

void ApplyKindDirective(std::wstring_view body, bool negated, bool isFolderDirective, ParsedQuery& out)
{
    if (body.empty()) {
        if (isFolderDirective) {
            if (negated)
                out.allowFolders = false;
            else
                out.allowFiles = false;
        } else {
            if (negated)
                out.allowFiles = false;
            else
                out.allowFolders = false;
        }
        return;
    }
    if (negated) {
        AddTextTerm(body, true, out, isFolderDirective ? TermKindScope::FoldersOnly : TermKindScope::FilesOnly);
        return;
    }
    if (isFolderDirective)
        out.allowFiles = false;
    else
        out.allowFolders = false;
    AddTextTerm(body, false, out);
}

} // namespace

namespace detail {

PreparedContext PrepareContext(const QueryContext& ctx, const ParsedQuery& query)
{
    PreparedContext prep;
    prep.foldedUserProfile = TrimTrailingSlashFolded(ctx.userProfileDir);
    prep.foldedProfilesRoot = TrimTrailingSlashFolded(ctx.profilesRootDir);
    if (prep.foldedProfilesRoot.empty() && !prep.foldedUserProfile.empty()) {
        const size_t slash = prep.foldedUserProfile.rfind(L'\\');
        if (slash != std::wstring::npos && slash > 2)
            prep.foldedProfilesRoot = prep.foldedUserProfile.substr(0, slash);
    }
    if (!prep.foldedUserProfile.empty()) {
        for (size_t i = 0; i < kBoostedSubfolders.size(); ++i)
            prep.boostedRoots[i] = prep.foldedUserProfile + L"\\" + std::wstring(kBoostedSubfolders[i]);
    }
    prep.frecency = (ctx.frecency && !ctx.frecency->Empty()) ? ctx.frecency.get() : nullptr;
    prep.nowFileTime = ctx.nowFileTime != 0 ? ctx.nowFileTime : CurrentUtcFileTime();
    prep.resolvedDateFilters = ResolveDateFilters(query.dateFilters, prep.nowFileTime);
    prep.maxResults = std::clamp<size_t>(ctx.maxResults, 1, 1024);
    prep.sortMode = ctx.sortMode;
    prep.enforcePrivacy = ctx.enforcePrivacy;
    prep.isBroadQuery = IsBroadQuery(query);
    prep.exemptBuildPenalty = QueryRequestsBuildExt(query);
    prep.exemptPfPenalty = QueryRequestsExtension(query, "pf");
    prep.exemptMuiPenalty = QueryRequestsExtension(query, "mui");
    prep.exemptLnkPenalty = QueryRequestsExtension(query, "lnk");
    return prep;
}

uint16_t ClassifyFoldedDirPath(std::wstring_view foldedDir, const PreparedContext& ctx)
{
    uint16_t flags = kDirFlagReachable;
    if (IsNoisePath(foldedDir))
        flags |= kDirFlagNoise;
    if (ctx.enforcePrivacy && IsPathBlockedForPrivacy(foldedDir, ctx.foldedUserProfile, ctx.foldedProfilesRoot))
        flags |= kDirFlagBlocked;
    if (!ctx.foldedProfilesRoot.empty() && foldedDir == ctx.foldedProfilesRoot)
        flags |= kDirFlagIsProfilesRoot;

    const bool isStartMenu = ContainsPathSegment(foldedDir, L"\\start menu");
    const bool isDesktop = ContainsPathSegment(foldedDir, L"\\desktop");
    const bool isAppData = ContainsPathSegment(foldedDir, L"\\appdata");
    const bool hasDotSeg = HasAnyDotSegment(foldedDir);
    const bool isExternalAppCache = ContainsPathSegment(foldedDir, L"\\userdata\\roaming") || ContainsPathSegment(foldedDir, L"\\userdata\\local");

    if ((flags & kDirFlagNoise) == 0 && (isStartMenu || isDesktop))
        flags |= kDirFlagAllowLnk;

    if (hasDotSeg || isExternalAppCache || (isAppData && !isStartMenu)) {
        flags |= kDirFlagModerateNoise;
        flags &= static_cast<uint16_t>(~kDirFlagAllowLnk);
    }

    if (!ctx.foldedUserProfile.empty()) {
        if (foldedDir == ctx.foldedUserProfile) {
            flags |= kDirFlagIsUserProfile | kDirFlagUserGeneral;
        } else if (IsUnderPrefix(foldedDir, ctx.foldedUserProfile) && (flags & (kDirFlagNoise | kDirFlagModerateNoise)) == 0 && !isStartMenu) {
            flags |= kDirFlagUserGeneral;
            for (const std::wstring& boosted : ctx.boostedRoots) {
                if (IsUnderPrefix(foldedDir, boosted)) {
                    flags |= kDirFlagUserPrimary;
                    break;
                }
            }
        }
    }
    return flags;
}

uint16_t RefineFlagsForChild(const VolumeStore& store, uint32_t parentIndex, uint16_t dirFlags, std::string_view foldedChildName, bool childAscii,
                             bool isFolder, const PreparedContext& ctx, std::wstring& scratchOrig, std::wstring& scratchFolded)
{
    uint16_t flags = dirFlags;
    if (ctx.enforcePrivacy) {
        if ((dirFlags & kDirFlagIsRoot) != 0 && foldedChildName == "system volume information")
            flags |= kDirFlagBlocked;
        if ((dirFlags & kDirFlagIsProfilesRoot) != 0) {
            scratchFolded.assign(ctx.foldedProfilesRoot);
            scratchFolded.push_back(L'\\');
            AppendUtf8AsWide(foldedChildName, childAscii, scratchFolded);
            if (IsPathBlockedForPrivacy(scratchFolded, ctx.foldedUserProfile, ctx.foldedProfilesRoot))
                flags |= kDirFlagBlocked;
        }
    }
    if (!isFolder)
        return flags;

    if (std::ranges::any_of(kSingleSegmentNoiseFoldersUtf8, [foldedChildName](std::string_view seg) { return foldedChildName == seg; })) {
        flags |= kDirFlagNoise;
        flags &= static_cast<uint16_t>(~(kDirFlagUserPrimary | kDirFlagUserGeneral | kDirFlagAllowLnk));
    } else if ((flags & kDirFlagNoise) == 0 &&
               std::ranges::any_of(kMultiSegmentNoiseLeafFoldersUtf8, [foldedChildName](std::string_view seg) { return foldedChildName == seg; })) {
        if (store.BuildDirectoryPathByIndexInto(parentIndex, scratchOrig)) {
            scratchFolded.resize(scratchOrig.size());
            for (size_t i = 0; i < scratchOrig.size(); ++i)
                scratchFolded[i] = FoldChar(scratchOrig[i]);
            scratchFolded.push_back(L'\\');
            AppendUtf8AsWide(foldedChildName, childAscii, scratchFolded);
            if (IsNoisePath(scratchFolded)) {
                flags |= kDirFlagNoise;
                flags &= static_cast<uint16_t>(~(kDirFlagUserPrimary | kDirFlagUserGeneral | kDirFlagAllowLnk));
            }
        }
    }

    if ((!foldedChildName.empty() && foldedChildName.front() == '.') || ((dirFlags & kDirFlagIsUserProfile) != 0 && foldedChildName == "appdata")) {
        flags |= kDirFlagModerateNoise;
        flags &= static_cast<uint16_t>(~(kDirFlagUserPrimary | kDirFlagUserGeneral | kDirFlagAllowLnk));
    } else if ((dirFlags & kDirFlagIsUserProfile) != 0) {
        if (std::ranges::any_of(kBoostedSubfoldersUtf8, [foldedChildName](std::string_view sub) { return foldedChildName == sub; }))
            flags |= kDirFlagUserPrimary;
    }
    return flags;
}

bool BuildTypoScanPlan(const ParsedQuery& query, TypoScanPlan& out)
{
    out = {};
    size_t positiveTextTerms = 0;
    uint32_t extMask = 0xFFFFFFFFu;
    bool hasExtRestriction = false;

    for (const QueryTerm& term : query.terms) {
        if (term.negated || term.matchPath)
            continue;
        if (term.isExt) {
            const uint32_t termMask = ExtensionTermLenMask(term.extensionsUtf8);
            if (termMask != 0) {
                extMask &= termMask;
                hasExtRestriction = true;
            }
            continue;
        }
        if (term.hasWildcard)
            continue;
        ++positiveTextTerms;
        if (term.folded.size() >= kMinTypoNeedleLen) {
            if (term.isAscii)
                out.minRequiredNameBytes = std::max(out.minRequiredNameBytes, term.foldedUtf8.size() - 1);
            if (out.primaryTypoTerm == nullptr || term.folded.size() > out.primaryTypoTerm->folded.size())
                out.primaryTypoTerm = &term;
        }
    }

    if (out.primaryTypoTerm == nullptr)
        return false;
    out.requiredExtLenMask = hasExtRestriction ? extMask : 0u;
    out.allowExactFallback = positiveTextTerms > 1;
    out.asciiPrimary = out.primaryTypoTerm->isAscii && out.primaryTypoTerm->foldedUtf8.size() >= 3;
    if (out.asciiPrimary) {
        out.q0 = out.primaryTypoTerm->foldedUtf8[0];
        out.q1 = out.primaryTypoTerm->foldedUtf8[1];
        out.q2 = out.primaryTypoTerm->foldedUtf8[2];
    }
    return true;
}

} // namespace detail

ParsedQuery ParseQuery(std::wstring_view raw)
{
    ParsedQuery out;
    const std::vector<std::wstring> tokens = TokenizeRawQuery(raw);
    for (const std::wstring& token : tokens) {
        std::wstring_view view(token);
        bool negated = false;
        if (!view.empty() && view.front() == L'!') {
            negated = true;
            view.remove_prefix(1);
        }
        if (view.empty())
            continue;

        if (StartsWithFolded(view, L"folder:")) {
            ApplyKindDirective(view.substr(7), negated, true, out);
            continue;
        }
        if (StartsWithFolded(view, L"file:")) {
            ApplyKindDirective(view.substr(5), negated, false, out);
            continue;
        }
        if (StartsWithFolded(view, L"ext:")) {
            ParseExtTerm(view.substr(4), negated, out);
            continue;
        }
        if (StartsWithFolded(view, L"size:")) {
            SizeFilter sf{};
            if (ParseSizeFilter(view.substr(5), negated, sf)) {
                out.sizeFilters.push_back(sf);
                continue;
            }
        }
        if (StartsWithFolded(view, L"dm:")) {
            DateFilter df{};
            if (ParseDateFilter(view.substr(3), negated, df)) {
                out.dateFilters.push_back(df);
                continue;
            }
        }
        AddTextTerm(view, negated, out);
    }

    out.empty = out.terms.empty() && out.sizeFilters.empty() && out.dateFilters.empty() && out.allowFiles && out.allowFolders;
    return out;
}

bool IsBroadQuery(const ParsedQuery& query)
{
    if (query.empty)
        return false;
    return std::ranges::none_of(query.terms, [](const QueryTerm& t) { return !t.negated && !t.isExt && !t.hasWildcard; });
}

size_t RecommendedCandidatePool(const ParsedQuery& query, size_t maxResults)
{
    const size_t clamped = std::clamp<size_t>(maxResults, 1, 512);
    if (IsBroadQuery(query))
        return std::clamp<size_t>(std::max<size_t>(clamped * 4, 400), clamped, 512);
    return std::clamp<size_t>(std::max<size_t>(clamped * 2, 100), clamped, 256);
}

bool IsPathBlockedForPrivacy(std::wstring_view foldedPath, std::wstring_view foldedUserProfile, std::wstring_view foldedProfilesRoot)
{
    if (ContainsPathSegment(foldedPath, L"\\system volume information"))
        return true;
    if (foldedProfilesRoot.empty())
        return false;
    if (foldedPath.size() <= foldedProfilesRoot.size() + 1)
        return false;
    if (!foldedPath.starts_with(foldedProfilesRoot) || foldedPath[foldedProfilesRoot.size()] != L'\\')
        return false;

    const size_t segStart = foldedProfilesRoot.size() + 1;
    const size_t segEnd = foldedPath.find(L'\\', segStart);
    const std::wstring_view userSeg = (segEnd == std::wstring_view::npos) ? foldedPath.substr(segStart) : foldedPath.substr(segStart, segEnd - segStart);
    if (userSeg == L"public")
        return false;
    if (!foldedUserProfile.empty() && IsUnderPrefix(foldedPath, foldedUserProfile))
        return false;
    return true;
}

bool IsNoisePath(std::wstring_view foldedPath)
{
    if (ContainsFeishuAha(foldedPath))
        return true;
    return std::ranges::any_of(kNoiseSegments, [foldedPath](std::wstring_view seg) { return ContainsPathSegment(foldedPath, seg); });
}

} // namespace atrium::index
