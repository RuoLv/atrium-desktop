#include "ui/spotlight_results.h"

#include "localization.h"

#include <gtest/gtest.h>

#include <set>
#include <string>
#include <vector>

using namespace atrium;
using namespace atrium::spotlight;

namespace {

// The rows' words are compared in English, whatever an earlier test or Windows chose.
class SpotlightResultsTest : public ::testing::Test {
protected:
    void SetUp() override { SetLanguage(L"en"); }
};

CatalogApp MakeCatalogApp(std::wstring name, std::wstring id, bool searchOnly = false, std::wstring target = {})
{
    CatalogApp a;
    a.name = std::move(name);
    if (searchOnly && target.empty()) {
        a.target = L"ms-settings:" + id;
        a.id = L"system-setting:" + id;
    } else {
        a.id = std::move(id);
        a.target = std::move(target);
    }
    a.searchOnly = searchOnly;
    return a;
}

filesearch::Result MakeFile(std::wstring path, bool folder = false) { return {std::move(path), folder, 0, {}}; }

std::wstring PlainNamer(const std::wstring& folder) { return folder; }

std::vector<std::wstring> HeaderTitles(const Results& r)
{
    std::vector<std::wstring> out;
    for (const Row& row : r.Rows())
        if (row.header)
            out.push_back(row.text);
    return out;
}

const Row* FindHeader(const Results& r, const std::wstring& title)
{
    for (const Row& row : r.Rows())
        if (row.header && row.text == title)
            return &row;
    return nullptr;
}

size_t CountRowsInSection(const Results& r, const std::wstring& title)
{
    bool inSection = false;
    size_t count = 0;
    const auto& rows = r.Rows();
    for (int i = 0; i < int(rows.size()); ++i) {
        if (rows[size_t(i)].header) {
            if (inSection)
                break;
            inSection = rows[size_t(i)].text == title;
            continue;
        }
        if (inSection) {
            const Kind k = r.At(i).kind;
            if (k == Kind::ShowAll || k == Kind::Enhance)
                break;
            ++count;
        }
    }
    return count;
}

int FindRowByKey(const Results& r, const std::wstring& key)
{
    for (int i = 0; i < int(r.Rows().size()); ++i)
        if (r.RowKey(i) == key)
            return i;
    return -1;
}

TEST_F(SpotlightResultsTest, AllScopeSectionOrder)
{
    const std::vector<CatalogApp> catalog = {
        MakeCatalogApp(L"Notes", L"app.notes", false),
        MakeCatalogApp(L"Notepad", L"app.notepad", false),
        MakeCatalogApp(L"Notifications", L"set.notif", true),
    };
    const std::vector<filesearch::Result> files = {
        MakeFile(L"C:\\work\\notes_dir", true),
        MakeFile(L"C:\\work\\notes.txt", false),
    };
    Results model;
    model.SetQuery(L"not", Scope::All, catalog, {});
    EXPECT_TRUE(model.WantsFiles());
    model.SetFiles(files, files.size(), PlainNamer, {});

    const std::vector<std::wstring> expectedHeaders = {L"Top Hit", L"Applications", L"System Settings", L"Folders", L"Documents"};
    EXPECT_EQ(HeaderTitles(model), expectedHeaders);
    ASSERT_FALSE(model.Rows().empty());
    const int lastIdx = int(model.Rows().size()) - 1;
    EXPECT_FALSE(model.Rows().back().header);
    EXPECT_EQ(model.At(lastIdx).kind, Kind::ShowAll);
    EXPECT_EQ(model.At(lastIdx).title, L"Search in File Explorer");
}

TEST_F(SpotlightResultsTest, AnswersAppearFirstAndSuppressFiles)
{
    const std::vector<CatalogApp> catalog = {MakeCatalogApp(L"12*(3+4) Helper", L"app.calc", false)};
    const std::vector<filesearch::Result> files = {
        MakeFile(L"C:\\12_folder", true),
        MakeFile(L"C:\\12_file.txt", false),
    };
    Results calc;
    calc.SetQuery(L"12*(3+4)", Scope::All, catalog, {FileHint::EnableEnhanced});
    EXPECT_TRUE(calc.HasAnswers());
    EXPECT_FALSE(calc.WantsFiles());
    calc.SetFiles(files, files.size(), PlainNamer, {FileHint::EnableEnhanced});
    const std::vector<std::wstring> calcHeaders = HeaderTitles(calc);
    ASSERT_FALSE(calcHeaders.empty());
    EXPECT_EQ(calcHeaders.front(), L"Calculator");
    EXPECT_EQ(FindHeader(calc, L"Folders"), nullptr);
    EXPECT_EQ(FindHeader(calc, L"Documents"), nullptr);
    for (int i = 0; i < int(calc.Rows().size()); ++i) {
        if (calc.Rows()[size_t(i)].header)
            continue;
        const Kind k = calc.At(i).kind;
        EXPECT_NE(k, Kind::Folder);
        EXPECT_NE(k, Kind::File);
        EXPECT_NE(k, Kind::ShowAll);
        EXPECT_NE(k, Kind::Enhance);
    }

    Results conv;
    conv.SetQuery(L"5 km to mi", Scope::All, {}, {});
    EXPECT_TRUE(conv.HasAnswers());
    EXPECT_FALSE(conv.WantsFiles());
    conv.SetFiles(files, files.size(), PlainNamer, {});
    const std::vector<std::wstring> convHeaders = HeaderTitles(conv);
    ASSERT_EQ(convHeaders.size(), 1u);
    EXPECT_EQ(convHeaders.front(), L"Conversion");
    ASSERT_EQ(conv.Rows().size(), 2u);
    EXPECT_EQ(conv.At(1).kind, Kind::Answer);
    EXPECT_EQ(conv.At(1).detail, L"5 km to mi");
    EXPECT_FALSE(conv.At(1).title.empty());
}

TEST_F(SpotlightResultsTest, TopHitPriorityAndDeduplication)
{
    // 1. App wins over setting and file; promoted app is excluded before applying the 7-item cap.
    std::vector<CatalogApp> catalog;
    catalog.reserve(8);
    for (int i = 0; i < 8; ++i)
        catalog.push_back(MakeCatalogApp(L"App" + std::to_wstring(i), L"app." + std::to_wstring(i), false));
    catalog.push_back(MakeCatalogApp(L"Appearance", L"set.app", true));
    Results withApp;
    withApp.SetQuery(L"app", Scope::All, catalog, {});
    withApp.SetFiles({MakeFile(L"C:\\apple.txt")}, 1, PlainNamer, {});
    ASSERT_EQ(CountRowsInSection(withApp, L"Top Hit"), 1u);
    EXPECT_EQ(withApp.At(1).app.id, L"app.0");
    EXPECT_EQ(CountRowsInSection(withApp, L"Applications"), 7u);
    const Row* appsHeader = FindHeader(withApp, L"Applications");
    ASSERT_NE(appsHeader, nullptr);
    EXPECT_EQ(appsHeader->section, 0u) << "7 remaining apps fit cap without expansion";
    EXPECT_TRUE(appsHeader->actionText.empty());
    int app0Count = 0;
    for (int i = 0; i < int(withApp.Rows().size()); ++i)
        if (!withApp.Rows()[size_t(i)].header && withApp.At(i).kind == Kind::App && withApp.At(i).app.id == L"app.0")
            ++app0Count;
    EXPECT_EQ(app0Count, 1);

    // 2. Without apps, prefix-matching setting becomes Top Hit; non-prefix setting does not.
    const std::vector<CatalogApp> settingsPrefix = {MakeCatalogApp(L"Bluetooth", L"set.bt", true)};
    Results withSetting;
    withSetting.SetQuery(L"blue", Scope::All, settingsPrefix, {});
    withSetting.SetFiles({MakeFile(L"C:\\blueprint.pdf")}, 1, PlainNamer, {});
    ASSERT_EQ(CountRowsInSection(withSetting, L"Top Hit"), 1u);
    EXPECT_EQ(withSetting.At(1).app.id, L"system-setting:set.bt");
    EXPECT_EQ(FindHeader(withSetting, L"System Settings"), nullptr);

    const std::vector<CatalogApp> settingsNonPrefix = {MakeCatalogApp(L"Add Bluetooth", L"set.addbt", true)};
    Results fileWins;
    fileWins.SetQuery(L"blue", Scope::All, settingsNonPrefix, {});
    fileWins.SetFiles({MakeFile(L"C:\\blueprint.pdf")}, 1, PlainNamer, {});
    ASSERT_EQ(CountRowsInSection(fileWins, L"Top Hit"), 1u);
    EXPECT_EQ(fileWins.At(1).path, L"C:\\blueprint.pdf");
    EXPECT_EQ(FindHeader(fileWins, L"Documents"), nullptr);

    // 3. With answers present, no file is promoted to Top Hit.
    Results withAnswer;
    withAnswer.SetQuery(L"2+2", Scope::All, {}, {});
    withAnswer.SetFiles({MakeFile(L"C:\\2+2.txt")}, 1, PlainNamer, {});
    EXPECT_EQ(FindHeader(withAnswer, L"Top Hit"), nullptr);
}

TEST_F(SpotlightResultsTest, CapsExpansionAndScopedLimits)
{
    std::vector<CatalogApp> catalog;
    catalog.reserve(90);
    for (int i = 0; i < 90; ++i)
        catalog.push_back(MakeCatalogApp(L"ToolX" + std::to_wstring(i), L"app." + std::to_wstring(i), false));
    for (int i = 0; i < 70; ++i)
        catalog.push_back(MakeCatalogApp(L"SettingX" + std::to_wstring(i), L"set." + std::to_wstring(i), true));
    std::vector<filesearch::Result> files;
    files.reserve(210);
    for (int i = 0; i < 210; ++i)
        files.push_back(MakeFile(L"C:\\d\\DirX" + std::to_wstring(i), true));
    for (int i = 0; i < 210; ++i)
        files.push_back(MakeFile(L"C:\\f\\DocX" + std::to_wstring(i), false));

    // All scope collapsed, fileTotal == files.size() -> "Show all (N)".
    Results allExact;
    allExact.SetQuery(L"x", Scope::All, catalog, {});
    allExact.SetFiles(files, files.size(), PlainNamer, {});
    EXPECT_EQ(CountRowsInSection(allExact, L"Applications"), kMaxApps);
    EXPECT_EQ(CountRowsInSection(allExact, L"System Settings"), kMaxSettings);
    EXPECT_EQ(CountRowsInSection(allExact, L"Folders"), kMaxFolders);
    EXPECT_EQ(CountRowsInSection(allExact, L"Documents"), kMaxFiles);
    EXPECT_EQ(FindHeader(allExact, L"Applications")->actionText, L"Show all (89)");
    EXPECT_EQ(FindHeader(allExact, L"Applications")->section, kSecApps);
    EXPECT_EQ(FindHeader(allExact, L"System Settings")->actionText, L"Show all (70)");
    EXPECT_EQ(FindHeader(allExact, L"Folders")->actionText, L"Show all (210)");
    EXPECT_EQ(FindHeader(allExact, L"Documents")->actionText, L"Show all (210)");

    // fileTotal > files.size() -> "Show more (N)" on file sections and "(N total)" on ShowAll.
    allExact.SetFiles(files, 1500, PlainNamer, {});
    EXPECT_EQ(allExact.FileTotal(), 1500u);
    EXPECT_EQ(FindHeader(allExact, L"Folders")->actionText, L"Show more (210)");
    EXPECT_EQ(FindHeader(allExact, L"Documents")->actionText, L"Show more (210)");
    EXPECT_EQ(allExact.At(int(allExact.Rows().size()) - 1).title, L"Search in File Explorer (1,500 total)");

    // Toggle sections -> "Show less" and all items shown.
    allExact.ToggleSection(kSecSettings, {});
    allExact.ToggleSection(kSecFiles, {});
    EXPECT_EQ(FindHeader(allExact, L"System Settings")->actionText, L"Show less");
    EXPECT_EQ(CountRowsInSection(allExact, L"System Settings"), 70u);
    EXPECT_EQ(FindHeader(allExact, L"Documents")->actionText, L"Show less");
    EXPECT_EQ(CountRowsInSection(allExact, L"Documents"), 210u);

    // Scoped limits: 80 / 60 / 200 / 200 and not expandable.
    Results appsOnly;
    appsOnly.SetQuery(L"x", Scope::Apps, catalog, {});
    EXPECT_EQ(CountRowsInSection(appsOnly, L"Applications"), kScopedApps);
    EXPECT_EQ(FindHeader(appsOnly, L"Applications")->section, 0u);
    EXPECT_TRUE(FindHeader(appsOnly, L"Applications")->actionText.empty());

    Results settingsOnly;
    settingsOnly.SetQuery(L"x", Scope::Settings, catalog, {});
    EXPECT_EQ(CountRowsInSection(settingsOnly, L"System Settings"), kScopedSettings);
    EXPECT_EQ(FindHeader(settingsOnly, L"System Settings")->section, 0u);

    Results filesOnly;
    filesOnly.SetQuery(L"x", Scope::Files, catalog, {});
    filesOnly.SetFiles(files, 1500, PlainNamer, {});
    EXPECT_EQ(CountRowsInSection(filesOnly, L"Folders"), kScopedFolders);
    EXPECT_EQ(CountRowsInSection(filesOnly, L"Documents"), kScopedFiles);
    EXPECT_EQ(FindHeader(filesOnly, L"Folders")->section, 0u);
    EXPECT_EQ(FindHeader(filesOnly, L"Documents")->section, 0u);
}

TEST_F(SpotlightResultsTest, WslQueryHintsAndEmptyStates)
{
    Results missing;
    missing.SetQuery(L"wsl:foo", Scope::All, {}, {FileHint::WslMissing});
    EXPECT_TRUE(missing.Empty());
    EXPECT_EQ(missing.Selected(), -1);
    EXPECT_EQ(missing.ShownCount(), 0u);
    ASSERT_EQ(missing.Rows().size(), 1u);
    EXPECT_TRUE(missing.Rows()[0].header);
    EXPECT_EQ(missing.Rows()[0].text, L"WSL is not installed");

    Results disabled;
    disabled.SetQuery(L"wsl:foo", Scope::All, {}, {FileHint::EnableWsl});
    ASSERT_EQ(disabled.Rows().size(), 1u);
    EXPECT_FALSE(disabled.Rows()[0].header);
    EXPECT_FALSE(disabled.Empty());
    EXPECT_EQ(disabled.Selected(), 0);
    EXPECT_EQ(disabled.At(0).kind, Kind::Enhance);
    EXPECT_EQ(disabled.At(0).title, L"Turn on WSL search in Settings");

    Results wsl;
    wsl.SetQuery(L"wsl:foo", Scope::All, {}, {});
    wsl.SetFiles({MakeFile(L"\\\\wsl.localhost\\Ubuntu\\etc\\foo.conf")}, 1, PlainNamer, {});
    for (int i = 0; i < int(wsl.Rows().size()); ++i)
        if (!wsl.Rows()[size_t(i)].header)
            EXPECT_NE(wsl.At(i).kind, Kind::ShowAll);
    ASSERT_NE(FindHeader(wsl, L"Documents"), nullptr);
}

TEST_F(SpotlightResultsTest, WslStatusHeaderOnlyEmptyAndSelectionSemantics)
{
    Results model;
    model.SetQuery(L"wsl:foo", Scope::All, {}, {FileHint::None});
    EXPECT_TRUE(model.WantsFiles());
    ASSERT_EQ(model.Rows().size(), 1u);
    EXPECT_TRUE(model.Rows()[0].header);
    EXPECT_EQ(model.Rows()[0].text, L"Searching WSL…");
    EXPECT_EQ(model.Selected(), -1);
    EXPECT_EQ(model.ShownCount(), 0u);
    EXPECT_TRUE(model.Empty()) << "footer is suppressed when only a status header exists";

    model.SetFiles({}, 0, PlainNamer, {FileHint::None});
    ASSERT_EQ(model.Rows().size(), 1u);
    EXPECT_TRUE(model.Rows()[0].header);
    EXPECT_EQ(model.Rows()[0].text, L"No WSL matches. Check that a distribution is running.");
    EXPECT_EQ(model.Selected(), -1);
    EXPECT_EQ(model.ShownCount(), 0u);
    EXPECT_TRUE(model.Empty());
}

TEST_F(SpotlightResultsTest, NonWslEnableEnhancedHint)
{
    Results model;
    model.SetQuery(L"report", Scope::All, {}, {FileHint::EnableEnhanced});
    ASSERT_EQ(model.Rows().size(), 2u);
    EXPECT_EQ(model.At(0).kind, Kind::ShowAll);
    EXPECT_EQ(model.At(0).title, L"Search in File Explorer");
    EXPECT_EQ(model.At(1).kind, Kind::Enhance);
    EXPECT_EQ(model.At(1).title, L"Turn on enhanced search in Settings to search every drive");
}

TEST_F(SpotlightResultsTest, EmptyQueryListsScopedCatalogSorted)
{
    const std::vector<CatalogApp> catalog = {
        MakeCatalogApp(L"Zed", L"app.zed", false),
        MakeCatalogApp(L"Alpha", L"app.alpha", false),
        MakeCatalogApp(L"Sound", L"set.sound", true),
        MakeCatalogApp(L"Display", L"set.display", true),
    };
    Results allEmpty;
    allEmpty.SetQuery(L"", Scope::All, catalog, {});
    EXPECT_TRUE(allEmpty.Rows().empty());
    EXPECT_TRUE(allEmpty.Empty());
    EXPECT_FALSE(allEmpty.WantsFiles());

    Results appsBuilt;
    appsBuilt.SetQuery(L"", Scope::Apps, catalog, {});
    EXPECT_EQ(HeaderTitles(appsBuilt), std::vector<std::wstring>{L"Applications"});
    ASSERT_EQ(appsBuilt.Rows().size(), 3u);
    EXPECT_EQ(appsBuilt.At(1).title, L"Alpha");
    EXPECT_EQ(appsBuilt.At(2).title, L"Zed");

    Results settingsBuilt;
    settingsBuilt.SetQuery(L"", Scope::Settings, catalog, {});
    EXPECT_EQ(HeaderTitles(settingsBuilt), std::vector<std::wstring>{L"System Settings"});
    ASSERT_EQ(settingsBuilt.Rows().size(), 3u);
    EXPECT_EQ(settingsBuilt.At(1).title, L"Display");
    EXPECT_EQ(settingsBuilt.At(2).title, L"Sound");
}

TEST_F(SpotlightResultsTest, IncrementalFileBackfillKeepsSelectionAndExpansion)
{
    std::vector<filesearch::Result> batch1;
    batch1.reserve(12);
    for (int i = 0; i < 12; ++i)
        batch1.push_back(MakeFile(L"C:\\docs\\my_doc_" + std::to_wstring(i)));

    Results model;
    model.SetQuery(L"doc", Scope::All, {}, {});
    model.SetFiles(batch1, batch1.size(), PlainNamer, {});
    model.ToggleSection(kSecFiles, {});
    EXPECT_EQ(FindHeader(model, L"Documents")->actionText, L"Show less");

    // Pick item 10 (visible because Documents is expanded).
    const int sel1 = FindRowByKey(model, L"C:\\docs\\my_doc_10");
    ASSERT_GE(sel1, 0);
    model.Select(sel1);
    const std::wstring wasKey = model.RowKey(model.Selected());

    // Second merged batch inserts new entries ahead of my_doc_10.
    std::vector<filesearch::Result> batch2 = {
        MakeFile(L"C:\\docs\\extra_doc_a"),
        MakeFile(L"C:\\docs\\extra_doc_b"),
    };
    batch2.insert(batch2.end(), batch1.begin(), batch1.end());
    model.SetFiles(batch2, batch2.size(), PlainNamer, {});
    EXPECT_EQ(FindHeader(model, L"Documents")->actionText, L"Show less");
    EXPECT_EQ(CountRowsInSection(model, L"Documents"), 14u);

    std::set<std::wstring> seenPaths;
    for (int i = 0; i < int(model.Rows().size()); ++i)
        if (!model.Rows()[size_t(i)].header && !model.At(i).path.empty())
            EXPECT_TRUE(seenPaths.insert(model.At(i).path).second) << "no duplicate file rows";

    ASSERT_GE(model.Selected(), 0);
    EXPECT_EQ(model.RowKey(model.Selected()), wasKey);
    EXPECT_NE(model.Selected(), sel1);

    // Third batch drops the previously selected file -> falls back to the first non-header row.
    model.SetFiles({MakeFile(L"C:\\docs\\other_doc")}, 1, PlainNamer, {});
    ASSERT_GE(model.Selected(), 0);
    EXPECT_FALSE(model.Rows()[size_t(model.Selected())].header);
    EXPECT_EQ(model.RowKey(model.Selected()), L"C:\\docs\\other_doc");
}

TEST_F(SpotlightResultsTest, SelectionTracksFilePromotedToTopHit)
{
    Results model;
    model.SetQuery(L"note", Scope::All, {}, {});
    model.SetFiles({MakeFile(L"C:\\notes\\note_first.txt"), MakeFile(L"C:\\notes\\note_target.txt")}, 2, PlainNamer, {});
    const int sel1 = FindRowByKey(model, L"C:\\notes\\note_target.txt");
    ASSERT_GT(sel1, 1) << "note_target.txt starts in Documents, below Top Hit";
    model.Select(sel1);
    const std::wstring wasKey = model.RowKey(model.Selected());

    // Second batch ranks note_target.txt first so it promotes from Documents into Top Hit.
    model.SetFiles({MakeFile(L"C:\\notes\\note_target.txt"), MakeFile(L"C:\\notes\\note_first.txt")}, 2, PlainNamer, {});
    ASSERT_EQ(model.Selected(), 1) << "row 0 is Top Hit header, row 1 is promoted Top Hit";
    EXPECT_EQ(model.RowKey(model.Selected()), wasKey);
}

TEST_F(SpotlightResultsTest, RefreshCatalogPreservesFilesExpansionAndSelection)
{
    const std::vector<CatalogApp> catalog1 = {MakeCatalogApp(L"DocApp", L"app.doc", false)};
    std::vector<filesearch::Result> files;
    files.reserve(12);
    for (int i = 0; i < 12; ++i)
        files.push_back(MakeFile(L"C:\\docs\\my_doc_" + std::to_wstring(i)));

    Results model;
    model.SetQuery(L"doc", Scope::All, catalog1, {});
    model.SetFiles(files, 50, PlainNamer, {});
    model.ToggleSection(kSecFiles, {});
    const int picked = FindRowByKey(model, L"C:\\docs\\my_doc_11");
    ASSERT_GE(picked, 0);
    model.Select(picked);

    const std::vector<CatalogApp> catalog2 = {
        MakeCatalogApp(L"DocApp", L"app.doc", false),
        MakeCatalogApp(L"DocViewer", L"app.docviewer", false),
    };
    model.RefreshCatalog(catalog2, {});
    EXPECT_EQ(model.FileTotal(), 50u);
    EXPECT_EQ(FindHeader(model, L"Documents")->actionText, L"Show less");
    EXPECT_EQ(CountRowsInSection(model, L"Documents"), 12u);
    EXPECT_EQ(model.RowKey(model.Selected()), L"C:\\docs\\my_doc_11");

    // Contrast: SetQuery clears files, expansion and selection.
    model.SetQuery(L"doc", Scope::All, catalog2, {});
    EXPECT_EQ(model.FileTotal(), 0u);
    EXPECT_EQ(FindHeader(model, L"Documents"), nullptr);
    EXPECT_EQ(model.RowKey(model.Selected()), L"app.doc");
}

TEST_F(SpotlightResultsTest, ScopeSwitchDropsOldFilesUntilNextSetFiles)
{
    const std::vector<CatalogApp> catalog = {MakeCatalogApp(L"Notes", L"app.notes", false)};
    Results model;
    model.SetQuery(L"note", Scope::All, catalog, {});
    model.SetFiles({MakeFile(L"C:\\notes\\old.txt")}, 1, PlainNamer, {});
    ASSERT_NE(FindHeader(model, L"Documents"), nullptr);

    // Switching scope with the same query drops previous file hits until a fresh SetFiles arrives.
    model.SetQuery(L"note", Scope::Files, catalog, {});
    EXPECT_EQ(model.GetScope(), Scope::Files);
    EXPECT_EQ(model.FileTotal(), 0u);
    EXPECT_EQ(FindHeader(model, L"Documents"), nullptr);

    model.SetFiles({MakeFile(L"C:\\notes\\fresh.txt")}, 1, PlainNamer, {});
    ASSERT_NE(FindHeader(model, L"Documents"), nullptr);
    EXPECT_EQ(FindRowByKey(model, L"C:\\notes\\old.txt"), -1);
    EXPECT_GE(FindRowByKey(model, L"C:\\notes\\fresh.txt"), 0);
}

TEST_F(SpotlightResultsTest, CollapseSectionWithSelectionFallsBackToFirstRow)
{
    std::vector<filesearch::Result> files;
    files.reserve(12);
    for (int i = 0; i < 12; ++i)
        files.push_back(MakeFile(L"C:\\docs\\my_doc_" + std::to_wstring(i)));

    Results model;
    model.SetQuery(L"doc", Scope::All, {}, {});
    model.SetFiles(files, files.size(), PlainNamer, {});
    model.ToggleSection(kSecFiles, {});
    const int hiddenRow = FindRowByKey(model, L"C:\\docs\\my_doc_11");
    ASSERT_GE(hiddenRow, 0);
    model.Select(hiddenRow);
    EXPECT_EQ(model.RowKey(model.Selected()), L"C:\\docs\\my_doc_11");

    // Collapsing hides my_doc_11 -> selection falls back to the first non-header row.
    model.ToggleSection(kSecFiles, {});
    EXPECT_EQ(FindRowByKey(model, L"C:\\docs\\my_doc_11"), -1);
    EXPECT_EQ(model.Selected(), 1);
    EXPECT_FALSE(model.Rows()[1].header);
    EXPECT_EQ(model.RowKey(model.Selected()), L"C:\\docs\\my_doc_0");
}

TEST_F(SpotlightResultsTest, MoveTargetSkipsHeadersAndClamps)
{
    const std::vector<CatalogApp> catalog = {
        MakeCatalogApp(L"Alpha", L"app.a", false),
        MakeCatalogApp(L"Alpha Two", L"app.a2", false),
        MakeCatalogApp(L"Alpha Three", L"app.a3", false),
    };
    Results model;
    model.SetQuery(L"alp", Scope::All, catalog, {});
    model.SetFiles({MakeFile(L"C:\\alpha.txt")}, 1, PlainNamer, {});
    // Rows: [0] H:Top Hit, [1] app.a, [2] H:Applications, [3] app.a2, [4] app.a3, [5] H:Documents, [6] alpha.txt, [7] ShowAll
    ASSERT_EQ(model.Selected(), 1);
    EXPECT_EQ(model.MoveTarget(1), 3);
    model.Select(3);
    EXPECT_EQ(model.MoveTarget(-1), 1);
    model.Select(1);
    EXPECT_EQ(model.MoveTarget(8), 7);
    model.Select(7);
    EXPECT_EQ(model.MoveTarget(-8), 1);
    EXPECT_EQ(model.MoveTarget(1), -1);
    model.Select(1);
    EXPECT_EQ(model.MoveTarget(-1), -1);
    EXPECT_EQ(model.MoveTarget(0), -1);

    Results headersOnly;
    headersOnly.SetQuery(L"wsl:foo", Scope::All, {}, {});
    EXPECT_EQ(headersOnly.MoveTarget(1), -1);

    Results empty;
    EXPECT_EQ(empty.MoveTarget(1), -1);
}

TEST_F(SpotlightResultsTest, SelectAndMoveTargetDoNotMutateRows)
{
    const std::vector<CatalogApp> catalog = {
        MakeCatalogApp(L"Alpha", L"app.a", false),
        MakeCatalogApp(L"Alpha Two", L"app.a2", false),
    };
    Results model;
    model.SetQuery(L"alp", Scope::All, catalog, {});
    model.SetFiles({MakeFile(L"C:\\alpha.txt")}, 1, PlainNamer, {});

    const std::vector<Row> before = model.Rows();
    const int target = model.MoveTarget(1);
    ASSERT_GE(target, 0);
    model.Select(target);
    model.Select(0); // header ignored
    const auto& after = model.Rows();
    ASSERT_EQ(after.size(), before.size());
    for (size_t i = 0; i < before.size(); ++i) {
        EXPECT_EQ(after[i].header, before[i].header);
        EXPECT_EQ(after[i].text, before[i].text);
        EXPECT_EQ(after[i].actionText, before[i].actionText);
        EXPECT_EQ(after[i].result, before[i].result);
        EXPECT_EQ(after[i].section, before[i].section);
    }
}

TEST_F(SpotlightResultsTest, ShownCountAndFormatCount)
{
    const std::vector<CatalogApp> catalog = {
        MakeCatalogApp(L"Alpha", L"app.a", false),
        MakeCatalogApp(L"Alpha Setting", L"set.a", true),
    };
    Results model;
    model.SetQuery(L"alp", Scope::All, catalog, {FileHint::EnableEnhanced});
    model.SetFiles({MakeFile(L"C:\\AlphaDir", true), MakeFile(L"C:\\alpha.txt", false)}, 2, PlainNamer, {FileHint::EnableEnhanced});
    // 1 app + 1 setting + 1 folder + 1 file = 4 shown (ShowAll and Enhance excluded).
    EXPECT_EQ(model.ShownCount(), 4u);

    EXPECT_EQ(FormatCount(0), L"0");
    EXPECT_EQ(FormatCount(9), L"9");
    EXPECT_EQ(FormatCount(999), L"999");
    EXPECT_EQ(FormatCount(1000), L"1,000");
    EXPECT_EQ(FormatCount(12345), L"12,345");
    EXPECT_EQ(FormatCount(1234567), L"1,234,567");
}

TEST_F(SpotlightResultsTest, MatchAppsPrefixPartitionAndSystemDeduplication)
{
    const std::vector<CatalogApp> catalog = {
        MakeCatalogApp(L"My Task Tool", L"app.mytask", false),
        MakeCatalogApp(L"Task Alias", L"sys.task.alias", true, L"C:\\Windows\\System32\\taskmgr.exe"),
        MakeCatalogApp(L"Task Manager", L"app.taskmgr", false, L"C:\\Windows\\System32\\taskmgr.exe"),
        MakeCatalogApp(L"Taskbar Helper", L"app.taskbar", false),
        MakeCatalogApp(L"Other Task", L"app.othertask", false),
    };
    Results model;
    model.SetQuery(L"task", Scope::Apps, catalog, {});
    // "Task Alias" (searchOnly) shares taskmgr.exe target with ordinary "Task Manager" and is deduplicated.
    ASSERT_EQ(model.Rows().size(), 5u); // 1 header + 4 apps
    EXPECT_EQ(model.At(1).title, L"Task Manager");
    EXPECT_EQ(model.At(2).title, L"Taskbar Helper");
    EXPECT_EQ(model.At(3).title, L"My Task Tool");
    EXPECT_EQ(model.At(4).title, L"Other Task");
}

TEST_F(SpotlightResultsTest, FileResultsSplitsPathAndUsesNamer)
{
    Results model;
    model.SetQuery(L"p", Scope::Files, {}, {});
    model.SetFiles({MakeFile(L"C:\\Users\\demo\\report.pdf", false), MakeFile(L"C:\\Projects", true), MakeFile(L"plain", false)}, 3,
                   [](const std::wstring& folder) { return L"[" + folder + L"]"; }, {});
    const int folderRow = FindRowByKey(model, L"C:\\Projects");
    const int pdfRow = FindRowByKey(model, L"C:\\Users\\demo\\report.pdf");
    const int plainRow = FindRowByKey(model, L"plain");
    ASSERT_GE(folderRow, 0);
    ASSERT_GE(pdfRow, 0);
    ASSERT_GE(plainRow, 0);
    EXPECT_EQ(model.At(folderRow).kind, Kind::Folder);
    EXPECT_EQ(model.At(folderRow).title, L"Projects");
    EXPECT_EQ(model.At(folderRow).detail, L"[C:\\]");
    EXPECT_EQ(model.At(pdfRow).kind, Kind::File);
    EXPECT_EQ(model.At(pdfRow).title, L"report.pdf");
    EXPECT_EQ(model.At(pdfRow).detail, L"[C:\\Users\\demo]");
    EXPECT_EQ(model.At(plainRow).kind, Kind::File);
    EXPECT_EQ(model.At(plainRow).title, L"plain");
    EXPECT_EQ(model.At(plainRow).detail, L"[]");
}

TEST_F(SpotlightResultsTest, FilesScopeSourceWslMatchesWslPrefix)
{
    const std::vector<CatalogApp> catalog = {MakeCatalogApp(L"FooApp", L"app.foo", false)};
    const std::vector<filesearch::Result> wslFiles = {MakeFile(L"\\\\wsl.localhost\\Ubuntu\\home\\alice\\foo.conf")};

    // Pending search: Files + Source::Wsl matches bare wsl: prefix status header and empty state.
    Results byChip, byPrefix;
    byChip.SetQuery(L"foo", Scope::Files, catalog, {FileHint::None}, Source::Wsl);
    byPrefix.SetQuery(L"wsl:foo", Scope::Files, catalog, {FileHint::None}, Source::All);
    EXPECT_EQ(byChip.GetSource(), Source::Wsl);
    EXPECT_EQ(byChip.EffectiveSource(), Source::Wsl);
    EXPECT_TRUE(byChip.OnlyWsl());
    EXPECT_EQ(byPrefix.EffectiveSource(), Source::Wsl);
    EXPECT_TRUE(byPrefix.OnlyWsl());
    ASSERT_EQ(byChip.Rows().size(), byPrefix.Rows().size());
    EXPECT_EQ(byChip.Rows()[0].text, L"Searching WSL…");
    EXPECT_EQ(byChip.Rows()[0].text, byPrefix.Rows()[0].text);
    EXPECT_TRUE(byChip.Empty());

    // No matches: identical empty-state header.
    byChip.SetFiles({}, 0, PlainNamer, {FileHint::None});
    byPrefix.SetFiles({}, 0, PlainNamer, {FileHint::None});
    ASSERT_EQ(byChip.Rows().size(), 1u);
    EXPECT_EQ(byChip.Rows()[0].text, L"No WSL matches. Check that a distribution is running.");
    EXPECT_EQ(byChip.Rows()[0].text, byPrefix.Rows()[0].text);

    // Matches present: no "Search in File Explorer" row.
    byChip.SetFiles(wslFiles, 1, PlainNamer, {FileHint::None});
    byPrefix.SetFiles(wslFiles, 1, PlainNamer, {FileHint::None});
    ASSERT_EQ(byChip.Rows().size(), byPrefix.Rows().size());
    for (int i = 0; i < int(byChip.Rows().size()); ++i)
        if (!byChip.Rows()[size_t(i)].header)
            EXPECT_NE(byChip.At(i).kind, Kind::ShowAll);
    ASSERT_NE(FindHeader(byChip, L"Documents"), nullptr);
}

TEST_F(SpotlightResultsTest, FilesScopeSourceWindowsAndAllScopeSourceIsolation)
{
    const std::vector<CatalogApp> catalog = {MakeCatalogApp(L"ReportTool", L"app.report", false)};

    // Files + Source::Windows keeps Explorer action and OnlyWsl == false.
    Results winOnly;
    winOnly.SetQuery(L"report", Scope::Files, catalog, {FileHint::EnableEnhanced}, Source::Windows);
    EXPECT_EQ(winOnly.GetSource(), Source::Windows);
    EXPECT_EQ(winOnly.EffectiveSource(), Source::Windows);
    EXPECT_FALSE(winOnly.OnlyWsl());
    ASSERT_EQ(winOnly.Rows().size(), 2u);
    EXPECT_EQ(winOnly.At(0).kind, Kind::ShowAll);
    EXPECT_EQ(winOnly.At(1).kind, Kind::Enhance);

    // All scope ignores source_ (only recognizes wsl: prefix).
    Results allScope;
    allScope.SetQuery(L"report", Scope::All, catalog, {}, Source::Wsl);
    EXPECT_EQ(allScope.EffectiveSource(), Source::All);
    EXPECT_FALSE(allScope.OnlyWsl());
    ASSERT_NE(FindHeader(allScope, L"Top Hit"), nullptr);
    EXPECT_EQ(allScope.At(int(allScope.Rows().size()) - 1).kind, Kind::ShowAll);

    // Explicit wsl: prefix overrides EffectiveSource regardless of source_.
    Results overrideWin;
    overrideWin.SetQuery(L"wsl:report", Scope::Files, catalog, {}, Source::Windows);
    EXPECT_EQ(overrideWin.EffectiveSource(), Source::Wsl);
    EXPECT_TRUE(overrideWin.OnlyWsl());
}

} // namespace
