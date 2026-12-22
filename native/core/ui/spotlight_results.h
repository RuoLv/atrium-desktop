// Spotlight's result model: owns the query, scope, catalog matches, file hits, sections and
// selection, keeping rows ready after every mutation without touching windows or D2D.
#pragma once

#include "shell/app_catalog.h"
#include "shell/file_search.h"
#include "shell/quick_answer.h"

#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <vector>

namespace atrium::spotlight {

enum class Kind { App, Setting, Folder, File, ShowAll, Enhance, Answer };
enum class Scope { All, Apps, Files, Settings }; // what the field searches (the buttons at its end)
enum class Source { All, Windows, Wsl };         // file source under Files scope (the filter chips below the field)

struct Result {
    Kind kind = Kind::App;
    std::wstring title, detail; // detail: a file's folder
    CatalogApp app;             // App, Setting
    std::wstring path;          // Folder, File
};

struct Row {
    bool header = false;
    std::wstring text;
    std::wstring actionText; // right-aligned expand/collapse label on a header
    int result = -1;         // into Results::results_
    uint8_t section = 0;     // non-zero when header toggles section expansion
};

inline constexpr size_t kMaxApps = 7, kMaxSettings = 4, kMaxFolders = 8, kMaxFiles = 10;
inline constexpr size_t kScopedApps = 80, kScopedSettings = 60, kScopedFolders = 200, kScopedFiles = 200; // one kind asked for
inline constexpr uint8_t kSecApps = 1, kSecSettings = 2, kSecFolders = 3, kSecFiles = 4;

// What hint sits at the end of the file area (chosen by Spotlight from backend state).
enum class FileHint { None, EnableEnhanced, EnableWsl, WslMissing };

struct Context {
    FileHint hint = FileHint::None;
};

using FolderNamer = std::function<std::wstring(const std::wstring& folder)>;

std::wstring FormatCount(uint64_t n);

class Results {
public:
    // Query, scope or file source changed: drops file results, expansion and selection, recomputes answers and catalog matches.
    void SetQuery(std::wstring query, Scope scope, std::span<const CatalogApp> catalog, const Context& context, Source source = Source::All);
    // Catalog refreshed: recomputes catalog matches and answers; keeps file results, expansion and selection by key.
    void RefreshCatalog(std::span<const CatalogApp> catalog, const Context& context);
    // File hits arrived (may be called again with merged WSL results): replaces files, keeps expansion and selection.
    void SetFiles(std::vector<filesearch::Result> found, uint64_t total, const FolderNamer& namer, const Context& context);
    // Expands or collapses a section in All scope; keeps selection by key.
    void ToggleSection(uint8_t section, const Context& context);

    bool WantsFiles() const;
    const std::wstring& Query() const { return query_; }
    Scope GetScope() const { return scope_; }
    Source GetSource() const { return source_; }
    Source EffectiveSource() const;
    bool OnlyWsl() const;
    bool HasAnswers() const { return !answers_.empty(); }
    const std::vector<Row>& Rows() const { return rows_; }
    const Result& At(int row) const { return results_[size_t(rows_[size_t(row)].result)]; }
    std::wstring RowKey(int row) const;
    int Selected() const { return sel_; }
    void Select(int row);
    int MoveTarget(int delta) const;
    uint64_t FileTotal() const { return fileTotal_; }
    size_t ShownCount() const;
    bool Empty() const { return results_.empty(); }

private:
    void MatchApps(std::span<const CatalogApp> catalog);
    void Rebuild(const Context& context);

    std::wstring query_;
    Scope scope_ = Scope::All;
    Source source_ = Source::All;
    std::vector<Result> apps_, files_;
    std::vector<quick::Answer> answers_;
    uint64_t fileTotal_ = 0;
    uint8_t expanded_ = 0; // bitmask of sections expanded inline in All scope
    bool filesReady_ = false;
    std::vector<Result> results_;
    std::vector<Row> rows_;
    int sel_ = -1;
};

} // namespace atrium::spotlight
