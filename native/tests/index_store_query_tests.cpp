// Unit tests for VolumeStore (add/rename/delete/path rebuild), QueryEngine, and FrecencyStore.
#include "frecency_store.h"
#include "ntfs_volume.h"
#include "pinyin_table.h"
#include "query.h"
#include "usn_journal.h"
#include "volume_store.h"

#include <gtest/gtest.h>
#include <winioctl.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace atrium::index;

constexpr uint64_t kRootFrn = 5;
constexpr uint64_t kHourTicks = 3600ULL * 10000000ULL;
constexpr uint64_t kDayTicks = 24ULL * kHourTicks;
constexpr uint64_t kNowTime = 133800000000000000ULL; // fixed UTC FILETIME for deterministic tests

VolumeStore MakeSampleStore()
{
    VolumeStore store(L"C:\\", kRootFrn, 0x1234ABCD);
    store.Upsert(10, kRootFrn, L"Windows", kFlagFolder);
    store.Upsert(11, 10, L"System32", kFlagFolder);
    store.Upsert(12, 11, L"kernel32.dll", kFlagHasMetadata, 800000, kNowTime - 30 * kDayTicks);
    store.Upsert(13, 10, L"WinSxS", kFlagFolder);
    store.Upsert(14, 13, L"amd64_pkg", kFlagFolder);
    store.Upsert(15, 14, L"kernel32.dll", kFlagHasMetadata, 800000, kNowTime - 1 * kDayTicks);

    store.Upsert(20, kRootFrn, L"Users", kFlagFolder);
    store.Upsert(21, 20, L"Alice", kFlagFolder);
    store.Upsert(22, 21, L"Documents", kFlagFolder);
    store.Upsert(23, 22, L"季度报告.docx", kFlagHasMetadata, 4096, kNowTime - 2 * kHourTicks);
    store.Upsert(24, 22, L"my report notes.txt", kFlagHasMetadata, 1024, kNowTime - 5 * kDayTicks);
    store.Upsert(25, 21, L"Desktop", kFlagFolder);
    store.Upsert(26, 25, L"report.docx", kFlagHasMetadata, 8192, kNowTime - 1 * kHourTicks);

    store.Upsert(30, 20, L"Bob", kFlagFolder);
    store.Upsert(31, 30, L"Documents", kFlagFolder);
    store.Upsert(32, 31, L"secret_report.docx", kFlagHasMetadata, 2048, kNowTime - 1 * kHourTicks);

    store.Upsert(40, 20, L"Public", kFlagFolder);
    store.Upsert(41, 40, L"Desktop", kFlagFolder);
    store.Upsert(42, 41, L"shared_report.docx", kFlagHasMetadata, 2048, kNowTime - 1 * kHourTicks);

    store.Upsert(50, kRootFrn, L"System Volume Information", kFlagFolder | kFlagHidden | kFlagSystem);
    store.Upsert(51, 50, L"report_tracking.log", kFlagHasMetadata, 512, kNowTime);

    store.Upsert(60, kRootFrn, L"$Recycle.Bin", kFlagFolder | kFlagHidden | kFlagSystem);
    store.Upsert(61, 60, L"report.docx", kFlagHasMetadata, 8192, kNowTime);

    store.Upsert(70, kRootFrn, L"Dev", kFlagFolder);
    store.Upsert(71, 70, L"node_modules", kFlagFolder);
    store.Upsert(72, 71, L"report.js", kFlagHasMetadata, 500, kNowTime);
    store.Upsert(73, 70, L"app.pdb", kFlagHasMetadata, 50000, kNowTime);
    store.Upsert(74, 70, L"app.cpp", kFlagHasMetadata, 5000, kNowTime - 10 * kDayTicks);
    return store;
}

TEST(VolumeStoreTest, AddRenameDeleteAndPathRebuild)
{
    VolumeStore store(L"C:\\", kRootFrn, 0xCAFEBABE);
    store.Upsert(100, kRootFrn, L"Projects", kFlagFolder);
    store.Upsert(101, 100, L"Atrium", kFlagFolder);
    store.Upsert(102, 101, L"Main.cpp", kFlagHasMetadata, 1234, kNowTime);

    EXPECT_EQ(store.Size(), 3u);
    EXPECT_EQ(store.BuildPath(kRootFrn), L"C:\\");
    EXPECT_EQ(store.BuildPath(100), L"C:\\Projects");
    EXPECT_EQ(store.BuildPath(102), L"C:\\Projects\\Atrium\\Main.cpp");

    // Rename file and move to another parent.
    store.Upsert(103, kRootFrn, L"Archive", kFlagFolder);
    EXPECT_TRUE(store.Rename(102, 103, L"OldMain.cpp", 0));
    EXPECT_EQ(store.BuildPath(102), L"C:\\Archive\\OldMain.cpp");
    ASSERT_NE(store.Find(102), nullptr);
    EXPECT_EQ(store.Find(102)->flags & kFlagHasMetadata, 0u);

    // Update metadata lazily.
    EXPECT_TRUE(store.UpdateMetadata(102, 9999, kNowTime + 42));
    FileMetadata meta{};
    EXPECT_TRUE(store.GetMetadata(102, meta));
    EXPECT_EQ(meta.size, 9999u);
    EXPECT_EQ(meta.lastWrite, kNowTime + 42);
    EXPECT_NE(store.Find(102)->flags & kFlagHasMetadata, 0u);

    // Delete middle record (exercises swap-remove and hash slot update).
    EXPECT_TRUE(store.Remove(101));
    EXPECT_FALSE(store.Remove(101));
    EXPECT_EQ(store.Find(101), nullptr);
    EXPECT_EQ(store.Size(), 3u);
    EXPECT_EQ(store.BuildPath(102), L"C:\\Archive\\OldMain.cpp");

    // Orphan and cycle safety.
    store.Upsert(200, 999999, L"orphan.txt", 0);
    EXPECT_TRUE(store.BuildPath(200).empty());
    store.Upsert(300, 301, L"cycleA", kFlagFolder);
    store.Upsert(301, 300, L"cycleB", kFlagFolder);
    EXPECT_TRUE(store.BuildPath(300).empty());

    // Compaction preserves all live names.
    store.CompactPool();
    EXPECT_EQ(store.BuildPath(102), L"C:\\Archive\\OldMain.cpp");
}

TEST(VolumeStoreTest, MemoryFootprintWithinTarget)
{
    // Test NTFS-style records (lazy metadata) and dense-metadata records against the ~80 B/file target.
    VolumeStore ntfsStore(L"C:", kRootFrn, 1);
    constexpr size_t kCount = 200000;
    ntfsStore.Reserve(kCount + 1);
    ntfsStore.Upsert(10, kRootFrn, L"Dir", kFlagFolder);
    for (uint64_t i = 0; i < kCount; ++i) {
        const std::wstring name = L"file_" + std::to_wstring(i) + L".txt";
        ntfsStore.Upsert(1000 + i, 10, name, 0);
    }
    ntfsStore.ShrinkToFit();
    const double ntfsBytesPerFile = static_cast<double>(ntfsStore.MemoryBytes()) / static_cast<double>(ntfsStore.Size());
    EXPECT_LT(ntfsBytesPerFile, 72.0) << "ntfsBytesPerFile=" << ntfsBytesPerFile;

    VolumeStore denseStore(L"D:", kRootFrn, 2);
    denseStore.Reserve(kCount + 1, true);
    denseStore.Upsert(10, kRootFrn, L"Dir", kFlagFolder);
    for (uint64_t i = 0; i < kCount; ++i) {
        const std::wstring name = L"file_" + std::to_wstring(i) + L".txt";
        denseStore.Upsert(1000 + i, 10, name, kFlagHasMetadata, i, kNowTime);
    }
    denseStore.ShrinkToFit();
    const double denseBytesPerFile = static_cast<double>(denseStore.MemoryBytes()) / static_cast<double>(denseStore.Size());
    EXPECT_LT(denseBytesPerFile, 88.0) << "denseBytesPerFile=" << denseBytesPerFile;
}

TEST(QueryEngineTest, ParsesOperatorsQuotesExclusionsWildcards)
{
    const ParsedQuery q = ParseQuery(L"\"my report\" !draft ext:doc;DOCX folder: \\Users\\ foo*bar");
    EXPECT_FALSE(q.empty);
    EXPECT_TRUE(q.allowFolders);
    EXPECT_FALSE(q.allowFiles);
    EXPECT_TRUE(q.hasPathTerms);
    ASSERT_EQ(q.terms.size(), 5u);
    EXPECT_EQ(q.terms[0].folded, L"my report");
    EXPECT_FALSE(q.terms[0].negated);
    EXPECT_EQ(q.terms[1].folded, L"draft");
    EXPECT_TRUE(q.terms[1].negated);
    EXPECT_TRUE(q.terms[2].isExt);
    ASSERT_EQ(q.terms[2].extensions.size(), 2u);
    EXPECT_EQ(q.terms[2].extensions[0], L"doc");
    EXPECT_EQ(q.terms[2].extensions[1], L"docx");
    const ParsedQuery comma = ParseQuery(L"report ext:doc,docx");
    ASSERT_EQ(comma.terms.size(), 2u);
    EXPECT_EQ(comma.terms[1].extensions, q.terms[2].extensions);
    EXPECT_TRUE(q.terms[3].matchPath);
    EXPECT_EQ(q.terms[3].folded, L"\\users\\");
    EXPECT_TRUE(q.terms[4].hasWildcard);
    EXPECT_EQ(q.terms[4].folded, L"foo*bar");

    EXPECT_TRUE(ParseQuery(L"   \t  ").empty);
    const ParsedQuery negKind = ParseQuery(L"!folder: report");
    EXPECT_FALSE(negKind.allowFolders);
    EXPECT_TRUE(negKind.allowFiles);
}

TEST(QueryEngineTest, FiltersByPathExtensionKindExclusionWildcardAndCjk)
{
    const VolumeStore store = MakeSampleStore();
    QueryContext ctx;
    ctx.userProfileDir = L"C:\\Users\\Alice";
    ctx.profilesRootDir = L"C:\\Users";
    ctx.nowFileTime = kNowTime;

    // CJK substring match.
    const SearchResult cjk = ExecuteQuery(store, L"报告", ctx);
    ASSERT_EQ(cjk.items.size(), 1u);
    EXPECT_EQ(cjk.items[0].path, L"C:\\Users\\Alice\\Documents\\季度报告.docx");

    // Path + extension + AND.
    const SearchResult pathAndExt = ExecuteQuery(store, L"\\Users\\ ext:docx", ctx);
    EXPECT_EQ(pathAndExt.totalMatches, 3u); // Alice/Documents, Alice/Desktop, Public/Desktop (Bob dropped!)

    // Quoted spaces + exclusion.
    const SearchResult quoted = ExecuteQuery(store, L"\"my report\" !docx", ctx);
    ASSERT_EQ(quoted.items.size(), 1u);
    EXPECT_EQ(quoted.items[0].path, L"C:\\Users\\Alice\\Documents\\my report notes.txt");

    // Folder / file restriction.
    const SearchResult folders = ExecuteQuery(store, L"folder: documents", ctx);
    ASSERT_EQ(folders.items.size(), 1u);
    EXPECT_TRUE(folders.items[0].folder);
    EXPECT_EQ(folders.items[0].path, L"C:\\Users\\Alice\\Documents");

    const SearchResult filesOnly = ExecuteQuery(store, L"file: documents", ctx);
    EXPECT_TRUE(filesOnly.items.empty());

    // Wildcard matching.
    const SearchResult wild = ExecuteQuery(store, L"kern*32.d?l", ctx);
    ASSERT_EQ(wild.items.size(), 2u);
    EXPECT_EQ(wild.items[0].path, L"C:\\Windows\\System32\\kernel32.dll");
}

TEST(QueryEngineTest, RankingOrderExactPrefixWordStartSubstringAndSignals)
{
    VolumeStore store(L"C:", kRootFrn, 1);
    store.Upsert(10, kRootFrn, L"Work", kFlagFolder);
    // Same folder, same timestamp: isolate pure name-match tiers.
    store.Upsert(11, 10, L"alpha", kFlagHasMetadata, 100, kNowTime - 5 * kDayTicks);           // exact full name
    store.Upsert(12, 10, L"alpha.txt", kFlagHasMetadata, 100, kNowTime - 5 * kDayTicks);       // exact stem
    store.Upsert(13, 10, L"alphabet.txt", kFlagHasMetadata, 100, kNowTime - 5 * kDayTicks);    // prefix
    store.Upsert(14, 10, L"my_alpha.txt", kFlagHasMetadata, 100, kNowTime - 5 * kDayTicks);    // word-start (_)
    store.Upsert(15, 10, L"myAlpha.txt", kFlagHasMetadata, 100, kNowTime - 5 * kDayTicks);     // word-start (camelCase)
    store.Upsert(16, 10, L"xalphax.txt", kFlagHasMetadata, 100, kNowTime - 5 * kDayTicks);     // substring

    QueryContext ctx;
    ctx.nowFileTime = kNowTime;
    ctx.enforcePrivacy = false;

    const SearchResult res = ExecuteQuery(store, L"alpha", ctx);
    ASSERT_EQ(res.items.size(), 6u);
    EXPECT_EQ(res.items[0].path, L"C:\\Work\\alpha");
    EXPECT_EQ(res.items[1].path, L"C:\\Work\\alpha.txt");
    EXPECT_EQ(res.items[2].path, L"C:\\Work\\alphabet.txt");
    // Both word-start matches must outrank substring and lose to prefix.
    EXPECT_TRUE(res.items[3].path == L"C:\\Work\\myAlpha.txt" || res.items[3].path == L"C:\\Work\\my_alpha.txt");
    EXPECT_TRUE(res.items[4].path == L"C:\\Work\\myAlpha.txt" || res.items[4].path == L"C:\\Work\\my_alpha.txt");
    EXPECT_EQ(res.items[5].path, L"C:\\Work\\xalphax.txt");
}

TEST(QueryEngineTest, RankingBoostsUserProfileAndPenalizesNoiseAndBuildIntermediates)
{
    const VolumeStore store = MakeSampleStore();
    QueryContext ctx;
    ctx.userProfileDir = L"C:\\Users\\Alice";
    ctx.profilesRootDir = L"C:\\Users";
    ctx.nowFileTime = kNowTime;

    // System32 kernel32.dll beats WinSxS kernel32.dll even though WinSxS copy is newer.
    const SearchResult k32 = ExecuteQuery(store, L"kernel32", ctx);
    ASSERT_EQ(k32.items.size(), 2u);
    EXPECT_EQ(k32.items[0].path, L"C:\\Windows\\System32\\kernel32.dll");
    EXPECT_EQ(k32.items[1].path, L"C:\\Windows\\WinSxS\\amd64_pkg\\kernel32.dll");

    // Alice's Desktop report.docx beats Public Desktop and crushes Recycle.Bin & node_modules.
    const SearchResult rep = ExecuteQuery(store, L"report", ctx);
    ASSERT_GE(rep.items.size(), 4u);
    EXPECT_EQ(rep.items[0].path, L"C:\\Users\\Alice\\Desktop\\report.docx");
    // Privacy: Bob's secret_report.docx and System Volume Information must NOT appear.
    for (const SearchHit& hit : rep.items) {
        EXPECT_EQ(hit.path.find(L"\\Bob\\"), std::wstring::npos) << hit.path;
        EXPECT_EQ(hit.path.find(L"System Volume Information"), std::wstring::npos) << hit.path;
    }
    // Noise items must rank last.
    EXPECT_GT(rep.items[0].score, rep.items.back().score + 15000);

    // Build intermediate (.pdb) penalized hard relative to .cpp even when .pdb is newer.
    const SearchResult app = ExecuteQuery(store, L"app", ctx);
    ASSERT_EQ(app.items.size(), 2u);
    EXPECT_EQ(app.items[0].path, L"C:\\Dev\\app.cpp");
    EXPECT_EQ(app.items[1].path, L"C:\\Dev\\app.pdb");
}

TEST(QueryEngineTest, RankingRecencyAndShorterPathTieBreakers)
{
    VolumeStore store(L"C:", kRootFrn, 1);
    store.Upsert(10, kRootFrn, L"Short", kFlagFolder);
    store.Upsert(11, 10, L"VeryLongSubdirectoryNameForDepthTesting", kFlagFolder);
    store.Upsert(12, 11, L"notes.txt", kFlagHasMetadata, 100, kNowTime - 10 * kDayTicks);
    store.Upsert(13, 10, L"notes.txt", kFlagHasMetadata, 100, kNowTime - 10 * kDayTicks);

    QueryContext ctx;
    ctx.nowFileTime = kNowTime;
    ctx.enforcePrivacy = false;
    const SearchResult shorter = ExecuteQuery(store, L"notes.txt", ctx);
    ASSERT_EQ(shorter.items.size(), 2u);
    EXPECT_EQ(shorter.items[0].path, L"C:\\Short\\notes.txt");

    // Now make the deeper file much more recent: recency beats mild path-length difference.
    store.UpdateMetadata(12, 100, kNowTime - 1 * kHourTicks);
    store.UpdateMetadata(13, 100, kNowTime - 300 * kDayTicks);
    const SearchResult recent = ExecuteQuery(store, L"notes.txt", ctx);
    ASSERT_EQ(recent.items.size(), 2u);
    EXPECT_EQ(recent.items[0].path, L"C:\\Short\\VeryLongSubdirectoryNameForDepthTesting\\notes.txt");
}

TEST(QueryEngineTest, MultiVolumeParallelScanResetsDirCacheAcrossVolumes)
{
    VolumeStore volC(L"C:", kRootFrn, 1);
    VolumeStore volD(L"D:", kRootFrn, 2);
    // Identical FRNs on both volumes to verify per-volume cache isolation.
    volC.Upsert(10, kRootFrn, L"Alpha", kFlagFolder);
    volD.Upsert(10, kRootFrn, L"Beta", kFlagFolder);
    for (uint64_t i = 0; i < 20000; ++i) {
        volC.Upsert(100 + i, 10, L"item_" + std::to_wstring(i) + L".txt", 0);
        volD.Upsert(100 + i, 10, L"item_" + std::to_wstring(i) + L".txt", 0);
    }
    volC.Upsert(99999, 10, L"needle_target.md", 0);
    volD.Upsert(99999, 10, L"needle_target.md", 0);

    const std::vector<const VolumeStore*> stores = {&volC, &volD};
    const ParsedQuery pq = ParseQuery(L"needle_target");
    QueryContext ctx;
    ctx.enforcePrivacy = false;
    ctx.maxThreads = 4;

    const SearchResult res = ExecuteQuery(stores, pq, ctx);
    ASSERT_EQ(res.items.size(), 2u);
    EXPECT_EQ(res.totalMatches, 2u);
    const bool hasC = (res.items[0].path == L"C:\\Alpha\\needle_target.md" || res.items[1].path == L"C:\\Alpha\\needle_target.md");
    const bool hasD = (res.items[0].path == L"D:\\Beta\\needle_target.md" || res.items[1].path == L"D:\\Beta\\needle_target.md");
    EXPECT_TRUE(hasC);
    EXPECT_TRUE(hasD);
}

TEST(QueryEngineTest, PenalizesExpandedNoiseSegmentsProfileDotFoldersAppDataAndNoiseExts)
{
    // Verify all P0-1 noise segments are recognized by IsNoisePath.
    EXPECT_TRUE(IsNoisePath(L"c:\\windows\\prefetch"));
    EXPECT_TRUE(IsNoisePath(L"c:\\windows\\servicing\\packages"));
    EXPECT_TRUE(IsNoisePath(L"c:\\windows\\softwaredistribution\\download"));
    EXPECT_TRUE(IsNoisePath(L"c:\\windows\\system32\\driverstore\\filerepository"));
    EXPECT_TRUE(IsNoisePath(L"c:\\program files\\windowsapps\\pkg"));
    EXPECT_TRUE(IsNoisePath(L"c:\\users\\alice\\appdata\\roaming\\microsoft\\windows\\recent"));
    EXPECT_TRUE(IsNoisePath(L"c:\\users\\alice\\appdata\\local\\crashdumps"));
    EXPECT_TRUE(IsNoisePath(L"d:\\dev\\pnpm-store\\v11"));
    EXPECT_TRUE(IsNoisePath(L"d:\\dev\\.pnpm-store\\v11"));
    EXPECT_TRUE(IsNoisePath(L"c:\\python\\lib\\site-packages\\docx"));
    EXPECT_TRUE(IsNoisePath(L"d:\\dev\\__pycache__"));
    EXPECT_TRUE(IsNoisePath(L"d:\\dev\\.venv\\lib"));
    EXPECT_TRUE(IsNoisePath(L"d:\\dev\\venv\\lib"));

    VolumeStore store(L"C:", kRootFrn, 1);
    store.Upsert(10, kRootFrn, L"Windows", kFlagFolder);
    store.Upsert(11, 10, L"Prefetch", kFlagFolder);
    store.Upsert(12, 11, L"ATRIUM.EXE-1234.pf", kFlagHasMetadata, 1024, kNowTime);
    store.Upsert(13, 10, L"System32", kFlagFolder);
    store.Upsert(14, 13, L"en-US", kFlagFolder);
    store.Upsert(15, 14, L"kernel32.dll.mui", kFlagHasMetadata, 1024, kNowTime);
    store.Upsert(16, 13, L"kernel32.dll", kFlagHasMetadata, 1024, kNowTime - 30 * kDayTicks);
    store.Upsert(17, 13, L"DriverStore", kFlagFolder);
    store.Upsert(18, 17, L"kernel32.dll", kFlagHasMetadata, 1024, kNowTime);

    store.Upsert(20, kRootFrn, L"Projects", kFlagFolder);
    store.Upsert(21, 20, L"Atrium", kFlagFolder);
    store.Upsert(22, 21, L"Atrium.exe", kFlagHasMetadata, 4096, kNowTime - 5 * kDayTicks);

    store.Upsert(30, kRootFrn, L"Users", kFlagFolder);
    store.Upsert(31, 30, L"Alice", kFlagFolder);
    store.Upsert(32, 31, L".gemini", kFlagFolder);
    store.Upsert(33, 32, L"Projects", kFlagFolder);
    store.Upsert(34, 31, L"AppData", kFlagFolder);
    store.Upsert(35, 34, L"Local", kFlagFolder);
    store.Upsert(36, 35, L"Atrium", kFlagFolder);
    store.Upsert(37, 34, L"Roaming", kFlagFolder);
    store.Upsert(38, 37, L"Microsoft", kFlagFolder);
    store.Upsert(39, 38, L"Windows", kFlagFolder);
    store.Upsert(40, 39, L"Recent", kFlagFolder);
    store.Upsert(41, 40, L"Atrium.lnk", kFlagHasMetadata, 512, kNowTime);
    store.Upsert(42, 39, L"Start Menu", kFlagFolder);
    store.Upsert(43, 42, L"Programs", kFlagFolder);
    store.Upsert(44, 43, L"Atrium.lnk", kFlagHasMetadata, 512, kNowTime - 2 * kDayTicks);
    store.Upsert(45, 31, L"Desktop", kFlagFolder);
    store.Upsert(46, 45, L"Atrium.lnk", kFlagHasMetadata, 512, kNowTime - 2 * kDayTicks);
    store.Upsert(47, 31, L"Documents", kFlagFolder);
    store.Upsert(48, 47, L"Atrium.lnk", kFlagHasMetadata, 512, kNowTime);

    store.Upsert(50, kRootFrn, L"Misc", kFlagFolder);
    store.Upsert(51, 50, L"sample.pf", kFlagHasMetadata, 256, kNowTime);
    store.Upsert(52, 50, L"sample.txt", kFlagHasMetadata, 256, kNowTime);

    QueryContext ctx;
    ctx.userProfileDir = L"C:\\Users\\Alice";
    ctx.profilesRootDir = L"C:\\Users";
    ctx.nowFileTime = kNowTime;

    // 1. Dot-folder under profile is penalized (-12000), not boosted: C:\Projects beats C:\Users\Alice\.gemini\Projects decisively.
    const SearchResult proj = ExecuteQuery(store, L"folder:Projects", ctx);
    ASSERT_EQ(proj.items.size(), 2u);
    EXPECT_EQ(proj.items[0].path, L"C:\\Projects");
    EXPECT_EQ(proj.items[1].path, L"C:\\Users\\Alice\\.gemini\\Projects");
    EXPECT_GT(proj.items[0].score, proj.items[1].score + 10000);

    // 2. AppData, Prefetch, Recent .lnk, and Documents .lnk are penalized; Desktop/Start Menu .lnk and Projects\Atrium stay at top.
    const SearchResult atr = ExecuteQuery(store, L"atrium", ctx);
    ASSERT_GE(atr.items.size(), 7u);
    auto scoreOf = [&atr](std::wstring_view target) -> int32_t {
        for (const SearchHit& h : atr.items) {
            if (h.path == target)
                return h.score;
        }
        return -999999;
    };
    EXPECT_GT(scoreOf(L"C:\\Users\\Alice\\Desktop\\Atrium.lnk"), scoreOf(L"C:\\Users\\Alice\\Documents\\Atrium.lnk") + 15000);
    EXPECT_GT(scoreOf(L"C:\\Users\\Alice\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\Programs\\Atrium.lnk"),
              scoreOf(L"C:\\Users\\Alice\\Documents\\Atrium.lnk") + 9000);
    EXPECT_GT(scoreOf(L"C:\\Projects\\Atrium"), scoreOf(L"C:\\Users\\Alice\\AppData\\Local\\Atrium") + 10000);
    EXPECT_GT(scoreOf(L"C:\\Projects\\Atrium\\Atrium.exe"), scoreOf(L"C:\\Windows\\Prefetch\\ATRIUM.EXE-1234.pf") + 20000);
    EXPECT_GT(scoreOf(L"C:\\Projects\\Atrium\\Atrium.exe"), scoreOf(L"C:\\Users\\Alice\\AppData\\Roaming\\Microsoft\\Windows\\Recent\\Atrium.lnk") + 20000);

    // 3. System32 kernel32.dll beats DriverStore copy and .mui language pack; querying ext:mui removes the .mui penalty.
    const SearchResult k32 = ExecuteQuery(store, L"kernel32", ctx);
    ASSERT_EQ(k32.items.size(), 3u);
    EXPECT_EQ(k32.items[0].path, L"C:\\Windows\\System32\\kernel32.dll");
    EXPECT_GT(k32.items[0].score, k32.items[1].score + 15000);
    const SearchResult k32Mui = ExecuteQuery(store, L"kernel32 ext:mui", ctx);
    ASSERT_EQ(k32Mui.items.size(), 1u);
    EXPECT_GT(k32Mui.items[0].score, 25000);

    // 4. .pf penalized on generic query, exempt when query asks for .pf.
    const SearchResult sample = ExecuteQuery(store, L"sample", ctx);
    ASSERT_EQ(sample.items.size(), 2u);
    EXPECT_EQ(sample.items[0].path, L"C:\\Misc\\sample.txt");
    EXPECT_GT(sample.items[0].score, sample.items[1].score + 15000);

    const SearchResult samplePf = ExecuteQuery(store, L"sample ext:pf", ctx);
    ASSERT_EQ(samplePf.items.size(), 1u);
    EXPECT_GT(samplePf.items[0].score, 30000);

    // 5. .lnk outside Start Menu / Desktop is exempt when query explicitly asks for ext:lnk.
    const SearchResult lnkExplicit = ExecuteQuery(store, L"atrium ext:lnk", ctx);
    auto scoreOfLnk = [&lnkExplicit](std::wstring_view target) -> int32_t {
        for (const SearchHit& h : lnkExplicit.items) {
            if (h.path == target)
                return h.score;
        }
        return -999999;
    };
    EXPECT_GT(scoreOfLnk(L"C:\\Users\\Alice\\Documents\\Atrium.lnk"), 35000);
}

TEST(QueryEngineTest, ExtPngNewestScreenshotsRegressionWithUsnAndLazyStatWriteback)
{
    // Part 1: Synthetic NTFS store where 120 older same-length screenshots precede 5 newest screenshots
    // (higher recordIndex) plus 200 short-path non-primary PNGs.
    {
        VolumeStore store(L"C:", kRootFrn, 1);
        store.Upsert(10, kRootFrn, L"Assets", kFlagFolder);
        for (uint64_t i = 0; i < 200; ++i)
            store.Upsert(1000 + i, 10, L"p_" + std::to_wstring(100 + i) + L".png", 0);

        store.Upsert(20, kRootFrn, L"Users", kFlagFolder);
        store.Upsert(21, 20, L"Alice", kFlagFolder);
        store.Upsert(22, 21, L"Pictures", kFlagFolder);
        store.Upsert(23, 22, L"Screenshots", kFlagFolder);
        for (uint64_t i = 0; i < 125; ++i) {
            wchar_t nameBuf[32]{};
            swprintf_s(nameBuf, L"shot_%03llu.png", static_cast<unsigned long long>(i));
            store.Upsert(2000 + i, 23, nameBuf, 0);
        }

        // Simulate USN events capturing timestamps for the 5 newest screenshots (recordIndex 120..124).
        for (uint64_t i = 120; i < 125; ++i) {
            wchar_t nameBuf[32]{};
            swprintf_s(nameBuf, L"shot_%03llu.png", static_cast<unsigned long long>(i));
            ParsedUsnRecord rec{};
            rec.frn = 2000 + i;
            rec.parentFrn = 23;
            rec.timeStamp = kNowTime - (125 - i) * kFileTimeTicksPerMinute * 5ULL;
            rec.reason = USN_REASON_FILE_CREATE | USN_REASON_CLOSE;
            rec.fileAttributes = FILE_ATTRIBUTE_ARCHIVE;
            rec.fileName = nameBuf;
            ASSERT_TRUE(ApplyUsnRecord(store, rec));
        }

        QueryContext ctx;
        ctx.userProfileDir = L"C:\\Users\\Alice";
        ctx.profilesRootDir = L"C:\\Users";
        ctx.nowFileTime = kNowTime;
        ctx.maxResults = 50;

        const ParsedQuery pq = ParseQuery(L"ext:png");
        EXPECT_TRUE(IsBroadQuery(pq));
        EXPECT_GE(RecommendedCandidatePool(pq, 50), 400u);

        const SearchResult res = ExecuteQuery(store, L"ext:png", ctx);
        ASSERT_EQ(res.items.size(), 50u);
        for (size_t rank = 0; rank < 5; ++rank) {
            wchar_t expected[96]{};
            swprintf_s(expected, L"C:\\Users\\Alice\\Pictures\\Screenshots\\shot_%03zu.png", 124 - rank);
            EXPECT_EQ(res.items[rank].path, expected) << "rank=" << rank;
        }
    }

    // Part 2: Cold NTFS store (zero mtimes) backed by real temp files: widened lazy-stat candidate pool
    // must keep all 70 user-primary screenshots (preferring user-primary over 100 short-path non-primary PNGs),
    // rank the 5 newest screenshots #1-#5, write compact mtimes back into VolumeStore, and avoid double-counting.
    wchar_t tempBuf[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tempBuf);
    const std::filesystem::path root =
        std::filesystem::path(tempBuf) / (L"atrium-recency-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    const std::filesystem::path nonPrimaryDir = root / L"a";
    const std::filesystem::path shotsDir = root / L"Users" / L"Alice" / L"Pictures" / L"Screenshots";
    std::filesystem::create_directories(nonPrimaryDir);
    std::filesystem::create_directories(shotsDir);

    auto writeFileWithTime = [](const std::filesystem::path& p, uint64_t ftVal) {
        {
            std::ofstream out(p, std::ios::binary | std::ios::trunc);
            out << "png";
        }
        HANDLE h = CreateFileW(p.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            FILETIME ft{};
            ft.dwLowDateTime = static_cast<DWORD>(ftVal & 0xFFFFFFFFULL);
            ft.dwHighDateTime = static_cast<DWORD>(ftVal >> 32);
            SetFileTime(h, nullptr, nullptr, &ft);
            CloseHandle(h);
        }
    };

    VolumeStore store(root.wstring(), kRootFrn, 42);
    store.Upsert(10, kRootFrn, L"a", kFlagFolder);
    for (uint64_t i = 0; i < 100; ++i) {
        wchar_t nameBuf[32]{};
        swprintf_s(nameBuf, L"p_%03llu.png", static_cast<unsigned long long>(i));
        writeFileWithTime(nonPrimaryDir / nameBuf, kNowTime - 30 * kDayTicks);
        store.Upsert(1000 + i, 10, nameBuf, 0);
    }

    store.Upsert(20, kRootFrn, L"Users", kFlagFolder);
    store.Upsert(21, 20, L"Alice", kFlagFolder);
    store.Upsert(22, 21, L"Pictures", kFlagFolder);
    store.Upsert(23, 22, L"Screenshots", kFlagFolder);
    for (uint64_t i = 0; i < 70; ++i) {
        wchar_t nameBuf[32]{};
        swprintf_s(nameBuf, L"shot_%03llu.png", static_cast<unsigned long long>(i));
        // Last 5 screenshots (65..69) are the newest (minutes ago); first 65 are 10 days old.
        const uint64_t mtime = (i >= 65) ? (kNowTime - (70 - i) * kFileTimeTicksPerMinute * 5ULL) : (kNowTime - 10 * kDayTicks);
        writeFileWithTime(shotsDir / nameBuf, mtime);
        store.Upsert(2000 + i, 23, nameBuf, 0); // cold NTFS: zero mtime in store
    }

    const ParsedQuery pq = ParseQuery(L"ext:png");
    QueryContext ctx;
    ctx.userProfileDir = (root / L"Users" / L"Alice").wstring();
    ctx.profilesRootDir = (root / L"Users").wstring();
    ctx.enforcePrivacy = false;
    ctx.nowFileTime = kNowTime;
    ctx.maxResults = RecommendedCandidatePool(pq, 50);

    const std::vector<const VolumeStore*> roStores = {&store};
    SearchResult cold = ExecuteQuery(roStores, pq, ctx);
    ASSERT_GE(cold.items.size(), 70u);
    PopulateLazyMetadata(cold.items, ctx.maxResults, kNowTime, 50);
    const std::vector<VolumeStore*> rwStores = {&store};
    WriteBackLazyMtimes(cold.items, rwStores);
    if (cold.items.size() > 50)
        cold.items.resize(50);

    ASSERT_EQ(cold.items.size(), 50u);
    for (size_t rank = 0; rank < 5; ++rank) {
        wchar_t suffix[32]{};
        swprintf_s(suffix, L"shot_%03zu.png", 69 - rank);
        EXPECT_TRUE(cold.items[rank].path.ends_with(suffix)) << "cold rank=" << rank << " path=" << cold.items[rank].path;
    }

    // Second query with maxResults = 50 (no lazy stat!) must already rank the 5 newest screenshots #1-#5 from written-back mtimes.
    QueryContext warmCtx = ctx;
    warmCtx.maxResults = 50;
    SearchResult warm = ExecuteQuery(roStores, pq, warmCtx);
    ASSERT_EQ(warm.items.size(), 50u);
    for (size_t rank = 0; rank < 5; ++rank) {
        wchar_t suffix[32]{};
        swprintf_s(suffix, L"shot_%03zu.png", 69 - rank);
        EXPECT_TRUE(warm.items[rank].path.ends_with(suffix)) << "warm rank=" << rank << " path=" << warm.items[rank].path;
    }

    // Re-running PopulateLazyMetadata must not double-add the recency bonus.
    const int32_t scoreBeforeRestat = warm.items[0].score;
    PopulateLazyMetadata(warm.items, 50, kNowTime, 50);
    EXPECT_NEAR(warm.items[0].score, scoreBeforeRestat, 5);

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

TEST(QueryEngineTest, NegatedFolderFileTermsAndStarExtLowering)
{
    // Verify *.ext lowering to O(1) extension fast path while preserving multi-dot and wildcard globs.
    const ParsedQuery starPdf = ParseQuery(L"*.PDF");
    ASSERT_EQ(starPdf.terms.size(), 1u);
    EXPECT_TRUE(starPdf.terms[0].isExt);
    EXPECT_FALSE(starPdf.terms[0].hasWildcard);
    EXPECT_FALSE(starPdf.terms[0].negated);
    ASSERT_EQ(starPdf.terms[0].extensions.size(), 1u);
    EXPECT_EQ(starPdf.terms[0].extensions[0], L"pdf");

    const ParsedQuery negStarTmp = ParseQuery(L"!*.tmp");
    ASSERT_EQ(negStarTmp.terms.size(), 1u);
    EXPECT_TRUE(negStarTmp.terms[0].isExt);
    EXPECT_TRUE(negStarTmp.terms[0].negated);
    EXPECT_EQ(negStarTmp.terms[0].extensions[0], L"tmp");

    const ParsedQuery tarGz = ParseQuery(L"*.tar.gz");
    ASSERT_EQ(tarGz.terms.size(), 1u);
    EXPECT_FALSE(tarGz.terms[0].isExt);
    EXPECT_TRUE(tarGz.terms[0].hasWildcard);

    const ParsedQuery globExt = ParseQuery(L"*.p?f");
    ASSERT_EQ(globExt.terms.size(), 1u);
    EXPECT_FALSE(globExt.terms[0].isExt);
    EXPECT_TRUE(globExt.terms[0].hasWildcard);

    // Verify !folder:term and !file:term semantics vs bare !folder: / !file:.
    const ParsedQuery negFolderTerm = ParseQuery(L"!folder:test");
    EXPECT_TRUE(negFolderTerm.allowFolders);
    EXPECT_TRUE(negFolderTerm.allowFiles);
    ASSERT_EQ(negFolderTerm.terms.size(), 1u);
    EXPECT_TRUE(negFolderTerm.terms[0].negated);
    EXPECT_EQ(negFolderTerm.terms[0].kindScope, TermKindScope::FoldersOnly);

    const ParsedQuery negFileTerm = ParseQuery(L"!file:test");
    EXPECT_TRUE(negFileTerm.allowFolders);
    EXPECT_TRUE(negFileTerm.allowFiles);
    ASSERT_EQ(negFileTerm.terms.size(), 1u);
    EXPECT_TRUE(negFileTerm.terms[0].negated);
    EXPECT_EQ(negFileTerm.terms[0].kindScope, TermKindScope::FilesOnly);

    VolumeStore store(L"C:", kRootFrn, 1);
    store.Upsert(10, kRootFrn, L"test", kFlagFolder);
    store.Upsert(11, kRootFrn, L"Projects", kFlagFolder);
    store.Upsert(12, 11, L"test.txt", 0);
    store.Upsert(13, 11, L"report.pdf", 0);
    store.Upsert(14, 11, L"archive.tar.gz", 0);

    QueryContext ctx;
    ctx.enforcePrivacy = false;

    // !folder:test excludes folder "test" but keeps file "test.txt" and folder "Projects".
    const SearchResult exclFolderTest = ExecuteQuery(store, L"!folder:test", ctx);
    auto hasPath = [](const SearchResult& sr, std::wstring_view target) {
        return std::ranges::any_of(sr.items, [target](const SearchHit& h) { return h.path == target; });
    };
    EXPECT_FALSE(hasPath(exclFolderTest, L"C:\\test"));
    EXPECT_TRUE(hasPath(exclFolderTest, L"C:\\Projects"));
    EXPECT_TRUE(hasPath(exclFolderTest, L"C:\\Projects\\test.txt"));

    // !file:test excludes file "test.txt" but keeps folder "test" and file "report.pdf".
    const SearchResult exclFileTest = ExecuteQuery(store, L"!file:test", ctx);
    EXPECT_TRUE(hasPath(exclFileTest, L"C:\\test"));
    EXPECT_TRUE(hasPath(exclFileTest, L"C:\\Projects\\report.pdf"));
    EXPECT_FALSE(hasPath(exclFileTest, L"C:\\Projects\\test.txt"));

    // Lowered *.pdf and non-lowered *.tar.gz both match accurately.
    const SearchResult pdfHits = ExecuteQuery(store, L"*.pdf", ctx);
    ASSERT_EQ(pdfHits.items.size(), 1u);
    EXPECT_EQ(pdfHits.items[0].path, L"C:\\Projects\\report.pdf");

    const SearchResult tarGzHits = ExecuteQuery(store, L"*.tar.gz", ctx);
    ASSERT_EQ(tarGzHits.items.size(), 1u);
    EXPECT_EQ(tarGzHits.items[0].path, L"C:\\Projects\\archive.tar.gz");
}

TEST(VolumeStoreTest, CompactPoolIfNeededTriggersAboveOneThirdWaste)
{
    VolumeStore store(L"C:", kRootFrn, 1);
    store.Upsert(10, kRootFrn, L"Dir", kFlagFolder);
    for (uint64_t i = 0; i < 60; ++i)
        store.Upsert(100 + i, 10, L"document_name_" + std::to_wstring(1000 + i) + L".txt", 0);

    EXPECT_FALSE(store.CompactPoolIfNeeded());

    // Remove 10 of 60 (~16% waste) -> below 1/3 threshold, must not compact yet.
    for (uint64_t i = 0; i < 10; ++i)
        ASSERT_TRUE(store.Remove(100 + i));
    EXPECT_FALSE(store.CompactPoolIfNeeded());
    EXPECT_GT(store.Pool().WastedChars(), 0u);

    // Remove 20 more (30/60 = ~50% waste > 1/3) -> must compact and zero waste while preserving live paths.
    for (uint64_t i = 10; i < 30; ++i)
        ASSERT_TRUE(store.Remove(100 + i));
    EXPECT_TRUE(store.CompactPoolIfNeeded());
    EXPECT_EQ(store.Pool().WastedChars(), 0u);
    EXPECT_EQ(store.BuildPath(159), L"C:\\Dir\\document_name_1059.txt");
    EXPECT_FALSE(store.CompactPoolIfNeeded());
}

TEST(QueryEngineTest, PinyinInitialsFullPinyinPolyphonesAndUmlautMatching)
{
    EXPECT_EQ(PrimaryPinyinSyllable(L'设'), "she");
    EXPECT_EQ(PrimaryPinyinSyllable(L'计'), "ji");
    EXPECT_EQ(PrimaryPinyinSyllable(L'报'), "bao");
    EXPECT_EQ(PrimaryPinyinSyllable(L'告'), "gao");

    VolumeStore store(L"D:", kRootFrn, 1);
    store.Upsert(10, kRootFrn, L"Work", kFlagFolder);
    store.Upsert(11, 10, L"设计", kFlagFolder);
    store.Upsert(12, 10, L"设计与参考", kFlagFolder);
    store.Upsert(13, 10, L"01_设计报告", kFlagFolder);
    store.Upsert(14, 10, L"季度设计报告.docx", 0);
    store.Upsert(15, 10, L"工程结构设计原理.md", 0);
    store.Upsert(16, 10, L"设计_报告.pdf", 0);
    store.Upsert(17, 10, L"银行账单.pdf", 0);
    store.Upsert(18, 10, L"行动计划.md", 0);
    store.Upsert(19, 10, L"重复测试.txt", 0);
    store.Upsert(20, 10, L"重要文件.txt", 0);
    store.Upsert(21, 10, L"音乐.mp3", 0);
    store.Upsert(22, 10, L"绿色方案.md", 0);
    store.Upsert(23, 10, L"策略.txt", 0);

    QueryContext ctx;
    ctx.enforcePrivacy = false;

    auto containsPath = [](const SearchResult& sr, std::wstring_view target) {
        return std::ranges::any_of(sr.items, [target](const SearchHit& h) { return h.path == target; });
    };

    // Initials: "sjbg" finds 设计报告 variants (including separator skip 设计_报告.pdf).
    const SearchResult sjbg = ExecuteQuery(store, L"sjbg", ctx);
    EXPECT_TRUE(containsPath(sjbg, L"D:\\Work\\01_设计报告"));
    EXPECT_TRUE(containsPath(sjbg, L"D:\\Work\\季度设计报告.docx"));
    EXPECT_TRUE(containsPath(sjbg, L"D:\\Work\\设计_报告.pdf"));

    // Extension filter combined with Pinyin initials.
    const SearchResult sjbgDocx = ExecuteQuery(store, L"ext:docx sjbg", ctx);
    ASSERT_EQ(sjbgDocx.items.size(), 1u);
    EXPECT_EQ(sjbgDocx.items[0].path, L"D:\\Work\\季度设计报告.docx");

    // Full pinyin: "sheji" finds 设计 and ranks exact stem above prefix / word-start / substring.
    const SearchResult sheji = ExecuteQuery(store, L"sheji", ctx);
    ASSERT_GE(sheji.items.size(), 5u);
    EXPECT_EQ(sheji.items[0].path, L"D:\\Work\\设计");
    EXPECT_TRUE(containsPath(sheji, L"D:\\Work\\设计与参考"));
    EXPECT_TRUE(containsPath(sheji, L"D:\\Work\\01_设计报告"));
    EXPECT_TRUE(containsPath(sheji, L"D:\\Work\\工程结构设计原理.md"));

    // Mixed full+initials and partial trailing syllable prefix.
    EXPECT_TRUE(containsPath(ExecuteQuery(store, L"shejibg", ctx), L"D:\\Work\\01_设计报告"));
    EXPECT_TRUE(containsPath(ExecuteQuery(store, L"shejiba", ctx), L"D:\\Work\\01_设计报告"));

    // Polyphones: 行(hang/xing), 重(zhong/chong), 乐(le/yue).
    EXPECT_TRUE(containsPath(ExecuteQuery(store, L"yinhang", ctx), L"D:\\Work\\银行账单.pdf"));
    EXPECT_TRUE(containsPath(ExecuteQuery(store, L"yhzd", ctx), L"D:\\Work\\银行账单.pdf"));
    EXPECT_TRUE(containsPath(ExecuteQuery(store, L"xingdong", ctx), L"D:\\Work\\行动计划.md"));
    EXPECT_TRUE(containsPath(ExecuteQuery(store, L"xdjh", ctx), L"D:\\Work\\行动计划.md"));
    EXPECT_TRUE(containsPath(ExecuteQuery(store, L"chongfu", ctx), L"D:\\Work\\重复测试.txt"));
    EXPECT_TRUE(containsPath(ExecuteQuery(store, L"zhongyao", ctx), L"D:\\Work\\重要文件.txt"));
    EXPECT_TRUE(containsPath(ExecuteQuery(store, L"yinyue", ctx), L"D:\\Work\\音乐.mp3"));

    // ü -> both 'v' and 'u' accepted.
    EXPECT_TRUE(containsPath(ExecuteQuery(store, L"lvse", ctx), L"D:\\Work\\绿色方案.md"));
    EXPECT_TRUE(containsPath(ExecuteQuery(store, L"luse", ctx), L"D:\\Work\\绿色方案.md"));
    EXPECT_TRUE(containsPath(ExecuteQuery(store, L"celve", ctx), L"D:\\Work\\策略.txt"));
    EXPECT_TRUE(containsPath(ExecuteQuery(store, L"celue", ctx), L"D:\\Work\\策略.txt"));
}

TEST(QueryEngineTest, TypoFallbackHandlesSingleEditAndTranspositionWhenExactHitsAreScarce)
{
    EXPECT_TRUE(IsDamerauDistanceAtMostOne(L"kernel32", L"kerenl32"));  // transposition
    EXPECT_TRUE(IsDamerauDistanceAtMostOne(L"Atrium", L"atrum"));       // deletion in query
    EXPECT_TRUE(IsDamerauDistanceAtMostOne(L"Atrium", L"atriuum"));     // insertion in query
    EXPECT_TRUE(IsDamerauDistanceAtMostOne(L"kernel32", L"kernal32"));  // substitution
    EXPECT_FALSE(IsDamerauDistanceAtMostOne(L"kernel32", L"kernxx32")); // distance 2

    VolumeStore store(L"C:", kRootFrn, 1);
    store.Upsert(10, kRootFrn, L"Windows", kFlagFolder);
    store.Upsert(11, 10, L"System32", kFlagFolder);
    store.Upsert(12, 11, L"kernel32.dll", 0);
    store.Upsert(13, 11, L"kernel32base.dll", 0);
    store.Upsert(20, kRootFrn, L"Projects", kFlagFolder);
    store.Upsert(21, 20, L"Atrium.exe", 0);
    store.Upsert(22, 20, L"atrium-desktop", kFlagFolder);

    QueryContext ctx;
    ctx.enforcePrivacy = false;

    // Transposition: "kerenl32" finds kernel32.dll (stem) and kernel32base.dll (prefix), stem ranked first.
    const SearchResult k32 = ExecuteQuery(store, L"kerenl32", ctx);
    ASSERT_EQ(k32.items.size(), 2u);
    EXPECT_EQ(k32.items[0].path, L"C:\\Windows\\System32\\kernel32.dll");
    EXPECT_EQ(k32.items[1].path, L"C:\\Windows\\System32\\kernel32base.dll");

    // Deletion: "atrum" finds Atrium.exe (stem) and atrium-desktop (prefix).
    const SearchResult atrum = ExecuteQuery(store, L"atrum", ctx);
    ASSERT_EQ(atrum.items.size(), 2u);
    EXPECT_EQ(atrum.items[0].path, L"C:\\Projects\\Atrium.exe");
    EXPECT_EQ(atrum.items[1].path, L"C:\\Projects\\atrium-desktop");

    // Substitution: "kernal32" finds kernel32.dll.
    const SearchResult subst = ExecuteQuery(store, L"kernal32", ctx);
    ASSERT_GE(subst.items.size(), 1u);
    EXPECT_EQ(subst.items[0].path, L"C:\\Windows\\System32\\kernel32.dll");

    // When exact matching already returns >= 5 hits, typo fallback must NOT run.
    for (uint64_t i = 0; i < 6; ++i)
        store.Upsert(100 + i, 20, L"alpha_" + std::to_wstring(i) + L".txt", 0);
    store.Upsert(200, 20, L"alhpa.txt", 0); // transposition of "alpha"
    const SearchResult abundant = ExecuteQuery(store, L"alpha", ctx);
    EXPECT_EQ(abundant.totalMatches, 6u);
    for (const SearchHit& h : abundant.items)
        EXPECT_NE(h.path, L"C:\\Projects\\alhpa.txt");

    // When exact returns 1..4 hits, exact hits stay ranked above typo hits and are not duplicated.
    store.Upsert(300, 20, L"quartz.txt", 0);
    store.Upsert(301, 20, L"quarz.txt", 0);
    const SearchResult scarce = ExecuteQuery(store, L"quartz", ctx);
    ASSERT_EQ(scarce.items.size(), 2u);
    EXPECT_EQ(scarce.totalMatches, 2u);
    EXPECT_EQ(scarce.items[0].path, L"C:\\Projects\\quartz.txt");
    EXPECT_EQ(scarce.items[1].path, L"C:\\Projects\\quarz.txt");
}

TEST(QueryEngineTest, PersistentWorkerPoolReusesThreadsAcrossParallelQueries)
{
    VolumeStore store(L"C:", kRootFrn, 1);
    constexpr size_t kRecords = 40000;
    store.Reserve(kRecords + 4);
    store.Upsert(10, kRootFrn, L"Data", kFlagFolder);
    for (uint64_t i = 0; i < kRecords; ++i)
        store.Upsert(100 + i, 10, L"entry_" + std::to_wstring(i) + L".dat", 0);
    store.Upsert(999999, 10, L"PoolTarget_Café.txt", 0);

    const std::vector<const VolumeStore*> stores = {&store};
    const ParsedQuery pq = ParseQuery(L"pooltarget_café");
    QueryContext ctx;
    ctx.enforcePrivacy = false;
    ctx.maxThreads = 4;

    // First parallel query warms the persistent worker pool.
    const SearchResult first = ExecuteQuery(stores, pq, ctx);
    ASSERT_EQ(first.items.size(), 1u);
    EXPECT_EQ(first.items[0].path, L"C:\\Data\\PoolTarget_Café.txt");
    const size_t spawnsAfterFirst = QueryWorkerPoolSpawnCount();
    EXPECT_GT(spawnsAfterFirst, 0u);

    // Subsequent parallel queries must reuse existing worker threads (zero new thread spawns).
    for (int iter = 0; iter < 10; ++iter) {
        const SearchResult res = ExecuteQuery(stores, pq, ctx);
        ASSERT_EQ(res.items.size(), 1u);
        EXPECT_EQ(res.items[0].path, L"C:\\Data\\PoolTarget_Café.txt");
    }
    EXPECT_EQ(QueryWorkerPoolSpawnCount(), spawnsAfterFirst);
}

TEST(VolumeStoreTest, SwapRemoveMaintainsParentIndexAndUnicodeCasePreservation)
{
    static_assert(sizeof(FileRecord) == 12);
    VolumeStore store(L"C:", kRootFrn, 1);
    store.Upsert(10, kRootFrn, L"DirToDelete", kFlagFolder);
    store.Upsert(11, 10, L"child_of_deleted.txt", 0);
    store.Upsert(20, kRootFrn, L"SurvivingDir", kFlagFolder);
    store.Upsert(21, 20, L"Café_V1.0.txt", 0);
    // Place another folder at the very back so swap-remove moves a folder into slot 0.
    store.Upsert(30, kRootFrn, L"TailDir", kFlagFolder);
    store.Upsert(31, 30, L"inside_tail.md", 0);
    store.Upsert(32, kRootFrn, L"TailFolderAtEnd", kFlagFolder);

    // Delete DirToDelete (index 0): TailFolderAtEnd swaps into slot 0, child_of_deleted becomes orphaned,
    // and SurvivingDir/TailDir children must keep exact paths.
    ASSERT_TRUE(store.Remove(10));
    EXPECT_TRUE(store.BuildPath(11).empty());
    EXPECT_EQ(store.BuildPath(21), L"C:\\SurvivingDir\\Café_V1.0.txt");
    EXPECT_EQ(store.BuildPath(31), L"C:\\TailDir\\inside_tail.md");
    EXPECT_EQ(store.BuildPath(32), L"C:\\TailFolderAtEnd");

    // Delete SurvivingDir child's sibling and move TailDir to verify folder-at-back child reparenting.
    ASSERT_TRUE(store.Remove(32));
    ASSERT_TRUE(store.Remove(11)); // removes index 1; TailDir's child or TailDir swaps cleanly
    EXPECT_EQ(store.BuildPath(21), L"C:\\SurvivingDir\\Café_V1.0.txt");
    EXPECT_EQ(store.BuildPath(31), L"C:\\TailDir\\inside_tail.md");
}

TEST(QueryEngineTest, PenalizesExternalDotFoldersAndThirdPartyAppCaches)
{
    EXPECT_TRUE(IsNoisePath(L"d:\\download app\\tencent\\xwechat_files\\wxid\\msg\\file"));
    EXPECT_TRUE(IsNoisePath(L"d:\\download app\\feishu\\7.30\\aha\\users\\abc\\.doubao\\.skills"));
    EXPECT_TRUE(IsNoisePath(L"d:\\tools\\.workbuddy\\plugins"));
    EXPECT_TRUE(IsNoisePath(L"c:\\programdata\\microsoft\\search\\data"));
    EXPECT_FALSE(IsNoisePath(L"d:\\projects\\aha\\notes"));

    VolumeStore store(L"D:", kRootFrn, 1);
    store.Upsert(10, kRootFrn, L"Users", kFlagFolder);
    store.Upsert(11, 10, L"Alice", kFlagFolder);
    store.Upsert(12, 11, L"Documents", kFlagFolder);
    store.Upsert(13, 12, L"药店零售代表AI使用案例.docx", kFlagHasMetadata, 4096, kNowTime - 2 * kDayTicks);
    store.Upsert(14, 12, L"土力学实验报告.pdf", kFlagHasMetadata, 8192, kNowTime - 1 * kDayTicks);

    store.Upsert(20, kRootFrn, L"Download App", kFlagFolder);
    store.Upsert(21, 20, L"Feishu", kFlagFolder);
    store.Upsert(22, 21, L"7.30", kFlagFolder);
    store.Upsert(23, 22, L"aha", kFlagFolder);
    store.Upsert(24, 23, L"users", kFlagFolder);
    store.Upsert(25, 24, L".doubao", kFlagFolder);
    store.Upsert(26, 25, L".skills", kFlagFolder);
    store.Upsert(27, 26, L"docx.py", kFlagHasMetadata, 1024, kNowTime);
    store.Upsert(28, 26, L"审计报告模板.md", kFlagHasMetadata, 1024, kNowTime);

    store.Upsert(30, 20, L"Tencent", kFlagFolder);
    store.Upsert(31, 30, L"xwechat_files", kFlagFolder);
    store.Upsert(32, 31, L"报告源文件_V1.0.md", kFlagHasMetadata, 2048, kNowTime);

    store.Upsert(40, kRootFrn, L"Tools", kFlagFolder);
    store.Upsert(41, 40, L".workbuddy", kFlagFolder);
    store.Upsert(42, 41, L"报告插件.md", kFlagHasMetadata, 512, kNowTime);
    store.Upsert(43, 40, L".custom_hidden", kFlagFolder);
    store.Upsert(44, 43, L"Projects", kFlagFolder);

    store.Upsert(50, kRootFrn, L"Projects", kFlagFolder);
    store.Upsert(51, 50, L"01_设计报告", kFlagFolder);
    store.Upsert(52, 50, L"报告源文件_V1.0.md", kFlagHasMetadata, 2048, kNowTime - 1 * kHourTicks);

    QueryContext ctx;
    ctx.userProfileDir = L"D:\\Users\\Alice";
    ctx.profilesRootDir = L"D:\\Users";
    ctx.nowFileTime = kNowTime;

    // 1. Real .docx under Documents decisively beats Feishu\...\aha\users\.doubao\.skills\docx.py.
    const SearchResult usersDocx = ExecuteQuery(store, L"\\Users\\ docx", ctx);
    ASSERT_GE(usersDocx.items.size(), 2u);
    EXPECT_EQ(usersDocx.items[0].path, L"D:\\Users\\Alice\\Documents\\药店零售代表AI使用案例.docx");

    // 2. Real project and Documents reports beat xwechat_files mirror and .workbuddy plugin.
    const SearchResult baogao = ExecuteQuery(store, L"报告", ctx);
    ASSERT_GE(baogao.items.size(), 4u);
    EXPECT_EQ(baogao.items[0].path, L"D:\\Projects\\报告源文件_V1.0.md");
    EXPECT_EQ(baogao.items[1].path, L"D:\\Users\\Alice\\Documents\\土力学实验报告.pdf");

    // 3. Pinyin initials "sjbg": D:\Projects\01_设计报告 beats Feishu\...\aha\审计报告模板.md.
    const SearchResult sjbg = ExecuteQuery(store, L"sjbg", ctx);
    ASSERT_GE(sjbg.items.size(), 2u);
    EXPECT_EQ(sjbg.items[0].path, L"D:\\Projects\\01_设计报告");

    // 4. Generic external dot-folder penalized (-12000) relative to D:\Projects.
    const SearchResult proj = ExecuteQuery(store, L"folder:Projects", ctx);
    ASSERT_EQ(proj.items.size(), 2u);
    EXPECT_EQ(proj.items[0].path, L"D:\\Projects");
    EXPECT_GT(proj.items[0].score, proj.items[1].score + 10000);
}

TEST(QueryEngineTest, FiltersBySizeAndDateModifiedAndSortsNewestFirst)
{
    constexpr uint64_t kMb = 1024ULL * 1024ULL;
    VolumeStore store(L"D:", kRootFrn, 1);
    store.Upsert(10, kRootFrn, L"Media", kFlagFolder);
    store.Upsert(11, 10, L"empty.txt", kFlagHasMetadata, 0, kNowTime - 30 * kDayTicks);
    store.Upsert(12, 10, L"alpha.txt", kFlagHasMetadata, 512, kNowTime - 20 * kDayTicks);           // exact stem, old, tiny
    store.Upsert(13, 10, L"clip_5mb.mp4", kFlagHasMetadata, 5 * kMb, kNowTime - 3 * kDayTicks);     // 3 days ago, 5 MB
    store.Upsert(14, 10, L"movie_25mb.mp4", kFlagHasMetadata, 25 * kMb, kNowTime - 1 * kHourTicks); // today, 25 MB
    store.Upsert(15, 10, L"z_alpha_recent.txt", kFlagHasMetadata, 12 * kMb, kNowTime - 5 * kFileTimeTicksPerMinute);

    QueryContext ctx;
    ctx.enforcePrivacy = false;
    ctx.nowFileTime = kNowTime;

    // 1. size:>10mb returns only files > 10 MiB (never folders).
    const SearchResult gt10mb = ExecuteQuery(store, L"size:>10mb", ctx);
    ASSERT_EQ(gt10mb.items.size(), 2u);
    for (const SearchHit& h : gt10mb.items) {
        EXPECT_FALSE(h.folder);
        EXPECT_GT(h.size, 10 * kMb);
    }

    // 2. size:1mb..10mb returns only clip_5mb.mp4.
    const SearchResult rangeSz = ExecuteQuery(store, L"size:1mb..10mb", ctx);
    ASSERT_EQ(rangeSz.items.size(), 1u);
    EXPECT_EQ(rangeSz.items[0].path, L"D:\\Media\\clip_5mb.mp4");

    // 3. size:empty returns empty.txt; !size:>10mb excludes >=10MB files.
    const SearchResult emptySz = ExecuteQuery(store, L"size:empty", ctx);
    ASSERT_EQ(emptySz.items.size(), 1u);
    EXPECT_EQ(emptySz.items[0].path, L"D:\\Media\\empty.txt");

    const SearchResult notBig = ExecuteQuery(store, L"file: !size:>10mb", ctx);
    EXPECT_EQ(notBig.items.size(), 3u);

    // 4. dm:today matches files modified since local midnight of kNowTime (movie_25mb and z_alpha_recent).
    const SearchResult dmToday = ExecuteQuery(store, L"dm:today", ctx);
    ASSERT_EQ(dmToday.items.size(), 2u);

    // 5. dm:7d matches files within last 7 days (clip_5mb, movie_25mb, z_alpha_recent).
    const SearchResult dm7d = ExecuteQuery(store, L"dm:7d", ctx);
    ASSERT_EQ(dm7d.items.size(), 3u);

    // 6. Combined ext + size + dm filter.
    const SearchResult combo = ExecuteQuery(store, L"ext:mp4 size:>10mb dm:7d", ctx);
    ASSERT_EQ(combo.items.size(), 1u);
    EXPECT_EQ(combo.items[0].path, L"D:\\Media\\movie_25mb.mp4");

    // 7. Recency sort mode ("newest first") overrides exact-stem relevance ordering.
    const SearchResult byRelevance = ExecuteQuery(store, L"alpha", ctx);
    ASSERT_EQ(byRelevance.items.size(), 2u);
    EXPECT_EQ(byRelevance.items[0].path, L"D:\\Media\\alpha.txt");

    ctx.sortMode = QuerySortMode::NewestFirst;
    const SearchResult byNewest = ExecuteQuery(store, L"alpha", ctx);
    ASSERT_EQ(byNewest.items.size(), 2u);
    EXPECT_EQ(byNewest.items[0].path, L"D:\\Media\\z_alpha_recent.txt");
    EXPECT_EQ(byNewest.items[1].path, L"D:\\Media\\alpha.txt");
    EXPECT_GT(byNewest.items[0].lastWrite, byNewest.items[1].lastWrite);
}

TEST(FrecencyStoreTest, ComputesDecayingBoostEnforcesBoundPersistsAndIsolatesPerSid)
{
    // 1. Boost math: monotonic in openCount, capped at kMaxFrecencyBonus, decays with age.
    EXPECT_EQ(ComputeFrecencyBonus(0, kNowTime, kNowTime), 0);
    const int32_t b1Now = ComputeFrecencyBonus(1, kNowTime, kNowTime);
    const int32_t b3Now = ComputeFrecencyBonus(3, kNowTime, kNowTime);
    const int32_t b20Now = ComputeFrecencyBonus(20, kNowTime, kNowTime);
    const int32_t b1Old = ComputeFrecencyBonus(1, kNowTime - 14 * kDayTicks, kNowTime);
    EXPECT_EQ(b1Now, 9000);
    EXPECT_GT(b3Now, b1Now);
    EXPECT_EQ(b20Now, kMaxFrecencyBonus);
    EXPECT_NEAR(b1Old, static_cast<double>(b1Now) / 2.0, 10.0);

    // 2. SID filename validation prevents traversal / invalid filenames.
    EXPECT_TRUE(IsValidSidFileStem(L"S-1-5-21-100-200-1001"));
    EXPECT_FALSE(IsValidSidFileStem(L""));
    EXPECT_FALSE(IsValidSidFileStem(L"..\\evil"));
    EXPECT_FALSE(IsValidSidFileStem(L"S-1-5-21\\bad"));
    EXPECT_FALSE(IsValidSidFileStem(L"S-1--5"));

    // 3. Bounded eviction keeps highest-scoring entries and drops oldest/lowest-scoring entries.
    FrecencyTable bounded(4);
    bounded.NoteOpened(L"C:\\Work\\hot.txt", kNowTime - 1 * kHourTicks);
    bounded.NoteOpened(L"C:\\Work\\hot.txt", kNowTime - 1 * kHourTicks);
    bounded.NoteOpened(L"C:\\Work\\hot.txt", kNowTime - 1 * kHourTicks);
    bounded.NoteOpened(L"C:\\Work\\stale.txt", kNowTime - 120 * kDayTicks);
    bounded.NoteOpened(L"C:\\Work\\mid1.txt", kNowTime - 2 * kDayTicks);
    bounded.NoteOpened(L"C:\\Work\\mid2.txt", kNowTime - 1 * kDayTicks);
    EXPECT_EQ(bounded.Size(), 4u);
    bounded.NoteOpened(L"C:\\Work\\fresh.txt", kNowTime);
    EXPECT_EQ(bounded.Size(), 4u);
    const auto snap = bounded.Snapshot();
    ASSERT_NE(snap, nullptr);
    EXPECT_GT(snap->BonusForFoldedPath("c:\\work\\hot.txt", kNowTime), 8000);
    EXPECT_GT(snap->BonusForFoldedPath("c:\\work\\fresh.txt", kNowTime), 4500);
    EXPECT_EQ(snap->BonusForFoldedPath("c:\\work\\stale.txt", kNowTime), 0); // evicted!

    // 4. Per-SID persistence, corrupt rejection, and zero cross-user leakage.
    wchar_t tempBuf[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tempBuf);
    const std::filesystem::path root =
        std::filesystem::path(tempBuf) / (L"atrium-frec-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    std::filesystem::create_directories(root);

    const std::wstring sidAlice = L"S-1-5-21-111-222-1001";
    const std::wstring sidBob = L"S-1-5-21-111-222-1002";
    {
        FrecencyManager mgr(root.wstring());
        mgr.NoteOpened(sidAlice, L"D:\\Projects\\atrium-desktop\\", kNowTime - 1 * kHourTicks);
        mgr.NoteOpened(sidAlice, L"d:/projects/atrium-desktop", kNowTime);
        EXPECT_EQ(mgr.SnapshotForSid(sidBob), nullptr);
        EXPECT_TRUE(std::filesystem::exists(mgr.FilePathForSid(sidAlice)));
        EXPECT_FALSE(std::filesystem::exists(mgr.FilePathForSid(sidBob)));
    }

    // Reload from disk in a fresh manager and verify query ranking boost for Alice only.
    FrecencyManager reloaded(root.wstring());
    const auto aliceSnap = reloaded.SnapshotForSid(sidAlice);
    ASSERT_NE(aliceSnap, nullptr);
    EXPECT_EQ(reloaded.SnapshotForSid(sidBob), nullptr);

    // Corrupt file rejection test.
    {
        const std::filesystem::path badPath = root / L"corrupt.frec";
        std::ofstream out(badPath, std::ios::binary);
        out << "not-a-valid-frecency-file";
        out.close();
        FrecencyTable badTbl;
        EXPECT_FALSE(badTbl.LoadFromFile(badPath.wstring()));
    }

    VolumeStore store(L"D:", kRootFrn, 1);
    store.Upsert(10, kRootFrn, L"Users", kFlagFolder);
    store.Upsert(11, 10, L"Alice", kFlagFolder);
    store.Upsert(12, 11, L"Documents", kFlagFolder);
    store.Upsert(13, 12, L"atrium_notes.txt", kFlagHasMetadata, 512, kNowTime - 1 * kHourTicks);
    store.Upsert(20, kRootFrn, L"Projects", kFlagFolder);
    store.Upsert(21, 20, L"atrium-desktop", kFlagFolder | kFlagHasMetadata, 0, kNowTime - 5 * kDayTicks);

    QueryContext ctx;
    ctx.userProfileDir = L"D:\\Users\\Alice";
    ctx.profilesRootDir = L"D:\\Users";
    ctx.nowFileTime = kNowTime;

    // Without frecency (or for Bob): Documents\atrium_notes.txt wins via +6000 user-primary boost.
    const SearchResult baseline = ExecuteQuery(store, L"atriu", ctx);
    ASSERT_EQ(baseline.items.size(), 2u);
    EXPECT_EQ(baseline.items[0].path, L"D:\\Users\\Alice\\Documents\\atrium_notes.txt");

    // With Alice's frecency snapshot: D:\Projects\atrium-desktop jumps to #1.
    ctx.frecency = aliceSnap;
    const SearchResult boosted = ExecuteQuery(store, L"atriu", ctx);
    ASSERT_EQ(boosted.items.size(), 2u);
    EXPECT_EQ(boosted.items[0].path, L"D:\\Projects\\atrium-desktop");
    EXPECT_GT(boosted.items[0].score, boosted.items[1].score);

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

TEST(FrecencyStoreTest, ConcurrentSnapshotForSidAndNoteOpenedStress)
{
    wchar_t tempBuf[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tempBuf);
    const std::filesystem::path root =
        std::filesystem::path(tempBuf) / (L"atrium-frec-race-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    std::filesystem::create_directories(root);

    const std::wstring sidAlice = L"S-1-5-21-555-666-1001";
    FrecencyManager mgr(root.wstring(), 64);
    mgr.NoteOpened(sidAlice, L"C:\\Work\\seed_item.txt", kNowTime);

    std::atomic<bool> done{false};
    std::thread writer([&mgr, &sidAlice, &done] {
        for (int i = 0; i < 200; ++i) {
            const std::wstring path = L"C:\\Work\\doc_" + std::to_wstring(i % 80) + L".txt";
            mgr.NoteOpened(sidAlice, path, kNowTime + static_cast<uint64_t>(i));
        }
        done.store(true, std::memory_order_release);
    });

    std::vector<std::thread> readers;
    readers.reserve(4);
    for (int t = 0; t < 4; ++t) {
        readers.emplace_back([&mgr, &sidAlice, &done] {
            while (!done.load(std::memory_order_acquire)) {
                const auto snap = mgr.SnapshotForSid(sidAlice);
                ASSERT_NE(snap, nullptr);
                EXPECT_FALSE(snap->Empty());
                (void)snap->MightMatchLeaf("doc_0.txt");
                (void)snap->BonusForFoldedPath("c:\\work\\doc_0.txt", kNowTime + 300);
            }
        });
    }

    writer.join();
    for (std::thread& r : readers)
        r.join();

    const auto finalSnap = mgr.SnapshotForSid(sidAlice);
    ASSERT_NE(finalSnap, nullptr);
    EXPECT_LE(finalSnap->Size(), 64u);
    EXPECT_GT(finalSnap->BonusForFoldedPath("c:\\work\\doc_79.txt", kNowTime + 300), 0);

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

TEST(VolumeStoreTest, ChildIndexHandlesNestedFolderDeleteAndSwapMove)
{
    VolumeStore store(L"C:", kRootFrn, 1);
    store.Upsert(10, kRootFrn, L"ParentA", kFlagFolder);
    store.Upsert(20, kRootFrn, L"ParentB", kFlagFolder);
    store.Upsert(21, 20, L"inside_b.txt", 0);
    // ChildD sits at the very end (lastIdx) while being a child of ParentA (idx 0).
    store.Upsert(30, 10, L"ChildD", kFlagFolder);
    store.Upsert(31, 30, L"deep.txt", 0);

    // Swap-removing ParentA (index 0) when lastIdx (index 4, deep.txt) or ParentB's child moves must keep ChildD orphaned
    // and ParentB intact; also test deleting ParentA when ChildD is at the very last slot.
    VolumeStore store2(L"C:", kRootFrn, 2);
    store2.Upsert(10, kRootFrn, L"ParentA", kFlagFolder); // idx 0
    store2.Upsert(20, kRootFrn, L"ParentB", kFlagFolder); // idx 1
    store2.Upsert(21, 20, L"inside_b.txt", 0);            // idx 2
    store2.Upsert(30, 10, L"ChildD", kFlagFolder);        // idx 3 (lastIdx, child of idx 0!)

    ASSERT_TRUE(store2.Remove(10));
    EXPECT_TRUE(store2.BuildPath(30).empty());
    EXPECT_EQ(store2.BuildPath(20), L"C:\\ParentB");
    EXPECT_EQ(store2.BuildPath(21), L"C:\\ParentB\\inside_b.txt");

    // Delete ParentB (which now has child inside_b.txt) and verify surviving orphans stay clean.
    ASSERT_TRUE(store2.Remove(20));
    EXPECT_TRUE(store2.BuildPath(21).empty());

    // Verify original store also orphans ChildD and deep.txt while keeping ParentB\inside_b.txt intact.
    ASSERT_TRUE(store.Remove(10));
    EXPECT_TRUE(store.BuildPath(30).empty());
    EXPECT_TRUE(store.BuildPath(31).empty());
    EXPECT_EQ(store.BuildPath(21), L"C:\\ParentB\\inside_b.txt");
}

} // namespace
