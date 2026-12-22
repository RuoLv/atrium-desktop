// Unit and temp-folder tests for binary IndexCache, USN record application, DirWalker/RDC, and VolumeManager hot-plug.
#include "dir_walker.h"
#include "index_cache.h"
#include "query.h"
#include "usn_journal.h"
#include "volume_manager.h"

#include <gtest/gtest.h>
#include <winioctl.h>

#include <filesystem>
#include <fstream>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace atrium::index;

struct TempDirGuard {
    std::filesystem::path dir;
    explicit TempDirGuard(std::wstring_view tag)
    {
        wchar_t tempBuf[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tempBuf);
        dir = std::filesystem::path(tempBuf) /
              (L"atrium-idx-test-" + std::wstring(tag) + L"-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
        std::filesystem::create_directories(dir);
    }
    ~TempDirGuard()
    {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
    TempDirGuard(const TempDirGuard&) = delete;
    TempDirGuard& operator=(const TempDirGuard&) = delete;
};

void WriteTextFile(const std::filesystem::path& path, std::string_view content)
{
    std::filesystem::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

TEST(IndexCacheTest, RoundTripAndCorruptCacheRejection)
{
    const TempDirGuard tmp(L"cache");
    constexpr uint32_t kSerial = 0xDEADBEEF;
    constexpr uint64_t kRoot = 5;

    VolumeStore src(L"C:", kRoot, kSerial);
    src.Upsert(10, kRoot, L"Users", kFlagFolder);
    src.Upsert(11, 10, L"Alice", kFlagFolder);
    src.Upsert(12, 11, L"季度报告.docx", kFlagHasMetadata, 123456, 133800000000000000ULL);
    src.Upsert(13, 11, L"plain.txt", 0);
    src.Upsert(14, 11, L"usn_touched.png", 0);
    constexpr uint64_t kUsnTs = 133800001200000000ULL;
    ASSERT_TRUE(src.UpdateMtime(14, kUsnTs));
    src.SetJournalState(0x01DB1234567890ABULL, 987654321LL);

    const std::wstring cachePath = CacheFilePath(tmp.dir.wstring(), kSerial);
    DWORD err = 0;
    ASSERT_TRUE(SaveVolumeCache(src, cachePath, &err)) << "err=" << err;

    VolumeStore loaded;
    ASSERT_TRUE(LoadVolumeCache(cachePath, kSerial, loaded, &err)) << "err=" << err;
    EXPECT_EQ(loaded.RootPath(), L"C:");
    EXPECT_EQ(loaded.RootFrn(), kRoot);
    EXPECT_EQ(loaded.VolumeSerial(), kSerial);
    EXPECT_EQ(loaded.JournalId(), 0x01DB1234567890ABULL);
    EXPECT_EQ(loaded.NextUsn(), 987654321LL);
    EXPECT_EQ(loaded.Size(), src.Size());
    EXPECT_EQ(loaded.BuildPath(12), L"C:\\Users\\Alice\\季度报告.docx");
    EXPECT_EQ(loaded.BuildPath(13), L"C:\\Users\\Alice\\plain.txt");
    EXPECT_EQ(loaded.BuildPath(14), L"C:\\Users\\Alice\\usn_touched.png");

    FileMetadata meta{};
    ASSERT_TRUE(loaded.GetMetadata(12, meta));
    EXPECT_EQ(meta.size, 123456u);
    EXPECT_EQ(meta.lastWrite, 133800000000000000ULL);
    EXPECT_FALSE(loaded.GetMetadata(13, meta));
    EXPECT_FALSE(loaded.GetMetadata(14, meta));
    EXPECT_EQ(loaded.MtimeFileTime(14), MinutesToFileTime(FileTimeToMinutes(kUsnTs)));

    // Wrong serial rejected.
    VolumeStore bad;
    EXPECT_FALSE(LoadVolumeCache(cachePath, 0x11112222, bad));

    // Read raw cache bytes for corruption tests.
    std::ifstream in(cachePath, std::ios::binary);
    std::vector<uint8_t> raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    ASSERT_GT(raw.size(), 96u);

    // 1. Truncated cache rejected.
    {
        const std::wstring truncPath = (tmp.dir / L"trunc.idx").wstring();
        std::ofstream out(truncPath, std::ios::binary);
        out.write(reinterpret_cast<const char*>(raw.data()), static_cast<std::streamsize>(raw.size() - 5));
        out.close();
        EXPECT_FALSE(LoadVolumeCache(truncPath, kSerial, bad));
    }

    // 2. Flipped payload byte rejected (checksum mismatch).
    {
        std::vector<uint8_t> flipped = raw;
        flipped.back() ^= 0xFFu;
        const std::wstring flipPath = (tmp.dir / L"flip_payload.idx").wstring();
        std::ofstream out(flipPath, std::ios::binary);
        out.write(reinterpret_cast<const char*>(flipped.data()), static_cast<std::streamsize>(flipped.size()));
        out.close();
        EXPECT_FALSE(LoadVolumeCache(flipPath, kSerial, bad));
    }

    // 3. Flipped header byte rejected.
    {
        std::vector<uint8_t> flipped = raw;
        flipped[12] ^= 0x01u;
        const std::wstring flipHdrPath = (tmp.dir / L"flip_hdr.idx").wstring();
        std::ofstream out(flipHdrPath, std::ios::binary);
        out.write(reinterpret_cast<const char*>(flipped.data()), static_cast<std::streamsize>(flipped.size()));
        out.close();
        EXPECT_FALSE(LoadVolumeCache(flipHdrPath, kSerial, bad));
    }

    // 4. Legacy cache v2 header rejected cleanly so VolumeManager migrates via full rebuild.
    {
        std::vector<uint8_t> v2Raw = raw;
        const uint32_t oldVersion = 2u;
        std::memcpy(v2Raw.data() + 4, &oldVersion, sizeof(oldVersion));
        const std::wstring v2Path = (tmp.dir / L"legacy_v2.idx").wstring();
        std::ofstream out(v2Path, std::ios::binary);
        out.write(reinterpret_cast<const char*>(v2Raw.data()), static_cast<std::streamsize>(v2Raw.size()));
        out.close();
        DWORD v2Err = ERROR_SUCCESS;
        EXPECT_FALSE(LoadVolumeCache(v2Path, kSerial, bad, &v2Err));
        EXPECT_EQ(v2Err, static_cast<DWORD>(ERROR_INVALID_DATA));
    }
}

TEST(IndexCacheTest, BulkRoundTripPreservesMultiLinkMftSizesLargeFilesAndMixedCaseUnicode)
{
    const TempDirGuard tmp(L"cache_v3");
    constexpr uint32_t kSerial = 0xCAFE1234u;
    constexpr uint64_t kRoot = 5;
    constexpr uint64_t kSharedFrn = (3ULL << 48u) | 777ULL;
    constexpr uint64_t kBigBytes = 6ULL * 1024ULL * 1024ULL * 1024ULL;
    constexpr uint64_t kTs = 133800001800000000ULL;

    VolumeStore src(L"D:", kRoot, kSerial);
    src.Reserve(16, false, true);
    src.BeginBulkBuild(16);
    // Insert children before parents (out-of-order MFT order) to test FinishBulkBuild + v3 bulk round-trip.
    src.AppendMftLink(kSharedFrn, 20, L"Café_V1.0.bin", 0, kBigBytes, kTs);
    src.AppendMftLink(kSharedFrn, 21, L"设计报告_V2.pdf", 0, kBigBytes, kTs);
    src.AppendMftLink(30, 20, L"small.txt", 0, 4096, kTs);
    src.AppendMftLink(20, kRoot, L"AlphaDir", kFlagFolder, 0, kTs);
    src.AppendMftLink(21, kRoot, L"BetaDir", kFlagFolder, 0, kTs);
    src.FinishBulkBuild();
    src.SetJournalState(0x01DB999988887777ULL, 555555LL);

    const std::wstring cachePath = CacheFilePath(tmp.dir.wstring(), kSerial);
    ASSERT_TRUE(SaveVolumeCache(src, cachePath));

    VolumeStore loaded;
    ASSERT_TRUE(LoadVolumeCache(cachePath, kSerial, loaded));
    EXPECT_EQ(loaded.Size(), src.Size());
    EXPECT_EQ(loaded.CountLinks(kSharedFrn), 2u);
    EXPECT_EQ(loaded.BuildPath(30), L"D:\\AlphaDir\\small.txt");

    FileMetadata meta{};
    ASSERT_TRUE(loaded.GetMetadata(kSharedFrn, meta));
    EXPECT_EQ(meta.size, kBigBytes);
    EXPECT_EQ(meta.lastWrite, MinutesToFileTime(FileTimeToMinutes(kTs)));

    QueryContext ctx;
    ctx.enforcePrivacy = false;
    const SearchResult hit1 = ExecuteQuery(loaded, L"café_v1.0", ctx);
    ASSERT_EQ(hit1.items.size(), 1u);
    EXPECT_EQ(hit1.items[0].path, L"D:\\AlphaDir\\Café_V1.0.bin");
    EXPECT_EQ(hit1.items[0].size, kBigBytes);

    const SearchResult hit2 = ExecuteQuery(loaded, L"sjbg", ctx);
    ASSERT_EQ(hit2.items.size(), 1u);
    EXPECT_EQ(hit2.items[0].path, L"D:\\BetaDir\\设计报告_V2.pdf");
}

TEST(UsnJournalTest, AppliesCreateRenameMoveModifyAndDeleteSequence)
{
    constexpr uint64_t kRoot = 5;
    VolumeStore store(L"C:", kRoot, 1);
    store.Upsert(10, kRoot, L"DirA", kFlagFolder);
    store.Upsert(11, kRoot, L"DirB", kFlagFolder);

    // Create file in DirA with a USN timestamp.
    constexpr uint64_t kCreateTs = 133800000600000000ULL;
    constexpr uint64_t kRenameTs = 133800003600000000ULL;
    ParsedUsnRecord rec{};
    rec.frn = 100;
    rec.parentFrn = 10;
    rec.timeStamp = kCreateTs;
    rec.reason = USN_REASON_FILE_CREATE;
    rec.fileAttributes = FILE_ATTRIBUTE_ARCHIVE;
    rec.fileName = L"draft.txt";
    EXPECT_TRUE(ApplyUsnRecord(store, rec));
    EXPECT_EQ(store.BuildPath(100), L"C:\\DirA\\draft.txt");
    EXPECT_EQ(store.MtimeFileTime(100), MinutesToFileTime(FileTimeToMinutes(kCreateTs)));

    // Populate metadata, then simulate rename old/new moving to DirB.
    store.UpdateMetadata(100, 42, 999);
    rec.reason = USN_REASON_RENAME_OLD_NAME;
    EXPECT_FALSE(ApplyUsnRecord(store, rec));
    EXPECT_EQ(store.BuildPath(100), L"C:\\DirA\\draft.txt");

    rec.parentFrn = 11;
    rec.timeStamp = kRenameTs;
    rec.reason = USN_REASON_RENAME_NEW_NAME | USN_REASON_CLOSE;
    rec.fileName = L"final.txt";
    EXPECT_TRUE(ApplyUsnRecord(store, rec));
    EXPECT_EQ(store.BuildPath(100), L"C:\\DirB\\final.txt");
    FileMetadata meta{};
    EXPECT_FALSE(store.GetMetadata(100, meta)); // cleared on modification/rename for fresh lazy stat
    EXPECT_EQ(store.MtimeFileTime(100), MinutesToFileTime(FileTimeToMinutes(kRenameTs)));

    // Delete file.
    rec.reason = USN_REASON_FILE_DELETE | USN_REASON_CLOSE;
    EXPECT_TRUE(ApplyUsnRecord(store, rec));
    EXPECT_EQ(store.Find(100), nullptr);
}

TEST(UsnJournalTest, HandlesMultiLinkHardLinksRenameDeleteAndLargeSizes)
{
    constexpr uint64_t kRoot = 5;
    constexpr uint64_t kSharedFrn = (4ULL << 48u) | 500ULL;
    constexpr uint64_t kLargeBytes = 5ULL * 1024ULL * 1024ULL * 1024ULL; // > 4 GiB
    constexpr uint64_t kMftTs = 133800000600000000ULL;
    constexpr uint64_t kUsnTs = 133800006600000000ULL;

    VolumeStore store(L"C:", kRoot, 1);
    store.AppendMftLink(10, kRoot, L"WinSxS", kFlagFolder, 0, kMftTs);
    store.AppendMftLink(11, kRoot, L"Drivers", kFlagFolder, 0, kMftTs);
    store.AppendMftLink(12, kRoot, L"Backup", kFlagFolder, 0, kMftTs);
    store.AppendMftLink(kSharedFrn, 10, L"acpi.sys", 0, kLargeBytes, kMftTs);
    store.AppendMftLink(kSharedFrn, 11, L"acpi.sys", 0, kLargeBytes, kMftTs);

    EXPECT_EQ(store.CountLinks(kSharedFrn), 2u);
    FileMetadata meta{};
    ASSERT_TRUE(store.GetMetadata(kSharedFrn, meta));
    EXPECT_EQ(meta.size, kLargeBytes);
    EXPECT_EQ(meta.lastWrite, MinutesToFileTime(FileTimeToMinutes(kMftTs)));

    QueryContext ctx;
    ctx.enforcePrivacy = false;
    auto queryPaths = [&]() {
        const SearchResult sr = ExecuteQuery(store, L"acpi", ctx);
        std::vector<std::wstring> paths;
        paths.reserve(sr.items.size());
        for (const SearchHit& h : sr.items)
            paths.push_back(h.path);
        return paths;
    };
    EXPECT_EQ(queryPaths().size(), 2u);

    // 1. Add a 3rd hard link via USN_REASON_HARD_LINK_CHANGE.
    ParsedUsnRecord rec{};
    rec.frn = kSharedFrn;
    rec.parentFrn = 12;
    rec.timeStamp = kUsnTs;
    rec.reason = USN_REASON_HARD_LINK_CHANGE;
    rec.fileAttributes = FILE_ATTRIBUTE_ARCHIVE;
    rec.fileName = L"acpi_copy.sys";
    EXPECT_TRUE(ApplyUsnRecord(store, rec));
    EXPECT_EQ(store.CountLinks(kSharedFrn), 3u);

    // 2. Rename ONLY the Drivers link to Backup\acpi_moved.sys; WinSxS and acpi_copy remain untouched.
    rec.parentFrn = 11;
    rec.fileName = L"acpi.sys";
    rec.reason = USN_REASON_RENAME_OLD_NAME;
    EXPECT_FALSE(ApplyUsnRecord(store, rec));
    EXPECT_EQ(store.CountLinks(kSharedFrn), 3u);

    rec.parentFrn = 12;
    rec.fileName = L"acpi_moved.sys";
    rec.reason = USN_REASON_RENAME_NEW_NAME | USN_REASON_CLOSE;
    EXPECT_TRUE(ApplyUsnRecord(store, rec));
    EXPECT_EQ(store.CountLinks(kSharedFrn), 3u);
    EXPECT_EQ(store.FindLinkIndex(kSharedFrn, 11, L"acpi.sys"), kInvalidRecordIndex);
    EXPECT_NE(store.FindLinkIndex(kSharedFrn, 10, L"acpi.sys"), kInvalidRecordIndex);
    EXPECT_NE(store.FindLinkIndex(kSharedFrn, 12, L"acpi_moved.sys"), kInvalidRecordIndex);
    EXPECT_NE(store.FindLinkIndex(kSharedFrn, 12, L"acpi_copy.sys"), kInvalidRecordIndex);

    // 3. Data modification preserves all 3 links and updates mtime on all of them.
    rec.parentFrn = 10;
    rec.fileName = L"acpi.sys";
    rec.timeStamp = kUsnTs + kFileTimeTicksPerMinute * 10ULL;
    rec.reason = USN_REASON_DATA_OVERWRITE | USN_REASON_CLOSE;
    EXPECT_TRUE(ApplyUsnRecord(store, rec));
    EXPECT_EQ(store.CountLinks(kSharedFrn), 3u);
    EXPECT_EQ(store.MtimeFileTimeAt(store.FindLinkIndex(kSharedFrn, 12, L"acpi_copy.sys")), MinutesToFileTime(FileTimeToMinutes(rec.timeStamp)));

    // 4. Deleting one link removes ONLY that link; other 2 links survive.
    rec.parentFrn = 12;
    rec.fileName = L"acpi_copy.sys";
    rec.reason = USN_REASON_FILE_DELETE | USN_REASON_CLOSE;
    EXPECT_TRUE(ApplyUsnRecord(store, rec));
    EXPECT_EQ(store.CountLinks(kSharedFrn), 2u);
    EXPECT_EQ(store.FindLinkIndex(kSharedFrn, 12, L"acpi_copy.sys"), kInvalidRecordIndex);
    EXPECT_NE(store.FindLinkIndex(kSharedFrn, 10, L"acpi.sys"), kInvalidRecordIndex);
    EXPECT_NE(store.FindLinkIndex(kSharedFrn, 12, L"acpi_moved.sys"), kInvalidRecordIndex);

    // 5. Deleting remaining links removes FRN completely.
    rec.parentFrn = 12;
    rec.fileName = L"acpi_moved.sys";
    EXPECT_TRUE(ApplyUsnRecord(store, rec));
    EXPECT_EQ(store.CountLinks(kSharedFrn), 1u);

    rec.parentFrn = 10;
    rec.fileName = L"acpi.sys";
    EXPECT_TRUE(ApplyUsnRecord(store, rec));
    EXPECT_EQ(store.CountLinks(kSharedFrn), 0u);
    EXPECT_EQ(store.Find(kSharedFrn), nullptr);
}

TEST(DirWalkerTest, WalksTempTreeAndTracksLiveChanges)
{
    const TempDirGuard tmp(L"walk");
    WriteTextFile(tmp.dir / L"docs" / L"alpha.txt", "hello world");
    WriteTextFile(tmp.dir / L"docs" / L"sub" / L"报告.md", "summary");
    WriteTextFile(tmp.dir / L"media" / L"pic.png", "12345");

    DirectoryIndex index;
    DirWalkOptions opts;
    opts.backgroundIoPriority = false;
    ASSERT_TRUE(index.WalkFull(tmp.dir.wstring(), opts));
    EXPECT_EQ(index.Store().Size(), 6u); // docs, sub, media, alpha.txt, 报告.md, pic.png

    QueryContext ctx;
    ctx.enforcePrivacy = false;
    const SearchResult cjk = ExecuteQuery(index.Store(), L"报告", ctx);
    ASSERT_EQ(cjk.items.size(), 1u);
    EXPECT_EQ(cjk.items[0].size, 7u);
    EXPECT_TRUE(cjk.items[0].hasMetadata);

    // Start live ReadDirectoryChangesW watcher on the temp tree.
    std::shared_mutex storeMutex;
    HANDLE stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE changeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE readyEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ASSERT_NE(stopEvent, nullptr);
    ASSERT_NE(changeEvent, nullptr);
    ASSERT_NE(readyEvent, nullptr);

    std::thread watcher([&tmp, &index, &storeMutex, stopEvent, changeEvent, readyEvent] {
        RunDirectoryWatchLoop(tmp.dir.wstring(), index, storeMutex, stopEvent, [changeEvent] { SetEvent(changeEvent); }, {}, readyEvent);
    });
    ASSERT_EQ(WaitForSingleObject(readyEvent, 5000), WAIT_OBJECT_0);

    auto waitForQueryCount = [&](std::wstring_view queryText, size_t expectedCount) {
        const ULONGLONG deadline = GetTickCount64() + 5000;
        while (GetTickCount64() < deadline) {
            {
                std::shared_lock lock(storeMutex);
                if (ExecuteQuery(index.Store(), queryText, ctx).items.size() == expectedCount)
                    return true;
            }
            WaitForSingleObject(changeEvent, 100);
        }
        return false;
    };

    // Create a new file and verify watcher indexes it.
    WriteTextFile(tmp.dir / L"docs" / L"live_created.txt", "abc");
    EXPECT_TRUE(waitForQueryCount(L"live_created.txt", 1));

    // Rename it and verify old name disappears and new name appears.
    std::filesystem::rename(tmp.dir / L"docs" / L"live_created.txt", tmp.dir / L"docs" / L"live_renamed.txt");
    EXPECT_TRUE(waitForQueryCount(L"live_renamed.txt", 1));
    EXPECT_TRUE(waitForQueryCount(L"live_created.txt", 0));

    // Delete it and verify it disappears.
    std::filesystem::remove(tmp.dir / L"docs" / L"live_renamed.txt");
    EXPECT_TRUE(waitForQueryCount(L"live_renamed.txt", 0));

    SetEvent(stopEvent);
    watcher.join();
    CloseHandle(readyEvent);
    CloseHandle(changeEvent);
    CloseHandle(stopEvent);
}

TEST(IndexCacheTest, UpgradeHelpersReplaceBinaryAndPruneOnlyIncompatibleCaches)
{
    const TempDirGuard tmp(L"upgrade");

    // 1. Atomic binary replacement creates target, overwrites existing target, and leaves no staging temp file.
    const std::filesystem::path src1 = tmp.dir / L"src1.bin";
    const std::filesystem::path src2 = tmp.dir / L"src2.bin";
    const std::filesystem::path dst = tmp.dir / L"sub" / L"AtriumIndexer.exe";
    WriteTextFile(src1, "old-binary-payload");
    WriteTextFile(src2, "new-upgraded-binary-payload");

    DWORD err = ERROR_SUCCESS;
    ASSERT_TRUE(ReplaceBinaryFileAtomically(src1.wstring(), dst.wstring(), &err)) << "err=" << err;
    ASSERT_TRUE(ReplaceBinaryFileAtomically(src2.wstring(), dst.wstring(), &err)) << "err=" << err;
    // Replacing a file with itself is a safe no-op.
    ASSERT_TRUE(ReplaceBinaryFileAtomically(dst.wstring(), dst.wstring(), &err)) << "err=" << err;

    std::ifstream in(dst, std::ios::binary);
    const std::string finalBytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    EXPECT_EQ(finalBytes, "new-upgraded-binary-payload");
    for (const auto& entry : std::filesystem::directory_iterator(dst.parent_path()))
        EXPECT_EQ(entry.path().filename(), L"AtriumIndexer.exe");

    // 2. PruneIncompatibleCacheFiles keeps current-version .idx and non-cache files, removes old-version .idx and .idx.tmp.*.
    const std::filesystem::path cacheDir = tmp.dir / L"cache";
    std::filesystem::create_directories(cacheDir / L"frecency");
    const std::wstring validIdx = CacheFilePath(cacheDir.wstring(), 0x11112222u);
    VolumeStore store(L"C:", 5, 0x11112222u);
    store.Upsert(10, 5, L"keep.txt", 0);
    ASSERT_TRUE(SaveVolumeCache(store, validIdx));

    auto writeLegacyIdx = [](const std::filesystem::path& p, uint32_t ver) {
        uint32_t hdr[2] = {kCacheMagic, ver};
        std::ofstream out(p, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(hdr), sizeof(hdr));
    };
    const std::filesystem::path legacyV1 = cacheDir / L"AAAAAAAA.idx";
    const std::filesystem::path legacyV2 = cacheDir / L"BBBBBBBB.idx";
    const std::filesystem::path staleTmp = cacheDir / L"CCCCCCCC.idx.tmp.9999";
    const std::filesystem::path logFile = cacheDir / L"indexer.log";
    const std::filesystem::path frecFile = cacheDir / L"frecency" / L"S-1-5-21-1.frec";
    writeLegacyIdx(legacyV1, 1u);
    writeLegacyIdx(legacyV2, 2u);
    WriteTextFile(staleTmp, "partial");
    WriteTextFile(logFile, "log");
    WriteTextFile(frecFile, "frec");

    EXPECT_EQ(PruneIncompatibleCacheFiles(cacheDir.wstring()), 3u);
    EXPECT_TRUE(std::filesystem::exists(validIdx));
    EXPECT_FALSE(std::filesystem::exists(legacyV1));
    EXPECT_FALSE(std::filesystem::exists(legacyV2));
    EXPECT_FALSE(std::filesystem::exists(staleTmp));
    EXPECT_TRUE(std::filesystem::exists(logFile));
    EXPECT_TRUE(std::filesystem::exists(frecFile));
}

TEST(VolumeManagerTest, SnapshotWritesRequireBothReplayWorkAndElapsedTime)
{
    constexpr ULONGLONG kHour = 60 * 60 * 1000;
    // A snapshot replacement and occasional file edits must not keep rewriting a large cache overnight.
    EXPECT_FALSE(ShouldSaveVolumeCache(4, 8 * kHour, false));
    EXPECT_FALSE(ShouldSaveVolumeCache(1000, 5 * 60 * 1000, false));
    EXPECT_FALSE(ShouldSaveVolumeCache(1000000, 60 * 1000, false));
    EXPECT_TRUE(ShouldSaveVolumeCache(50000, kHour, false));
    EXPECT_TRUE(ShouldSaveVolumeCache(1, 0, true));
    EXPECT_FALSE(ShouldSaveVolumeCache(0, 8 * kHour, true));
}

TEST(VolumeManagerTest, ServiceConfigParsesRemovableFlagWithDefaultOn)
{
    const TempDirGuard tmp(L"svccfg");
    // Missing config file defaults to removable indexing ON.
    EXPECT_TRUE(LoadIndexerServiceConfig(tmp.dir.wstring()).indexRemovableVolumes);

    const std::filesystem::path cfgPath = tmp.dir / L"indexer.cfg";
    WriteTextFile(cfgPath, "# comment\n  index_removable = 0 \n");
    EXPECT_FALSE(LoadIndexerServiceConfig(tmp.dir.wstring()).indexRemovableVolumes);

    WriteTextFile(cfgPath, "; opt-in explicitly\nindex_removable = true\n");
    EXPECT_TRUE(LoadIndexerServiceConfig(tmp.dir.wstring()).indexRemovableVolumes);

    WriteTextFile(cfgPath, "index_removable_volumes=off\n");
    EXPECT_FALSE(LoadIndexerServiceConfig(tmp.dir.wstring()).indexRemovableVolumes);
}

TEST(VolumeManagerTest, KeepsUnchangedMountsAcrossDriveLetterAndPathCasing)
{
    const VolumeInfo fixed{L'C', L"C:\\", L"NTFS", 0x1001u, true, true, false};
    EXPECT_TRUE(SameVolumeIdentity(fixed, fixed));
    auto next = fixed;
    next.driveLetter = L'c';
    next.rootPath = L"c:\\";
    EXPECT_TRUE(SameVolumeIdentity(fixed, next));
    EXPECT_TRUE(SameVolumeIdentity(next, fixed));
    next.serialNumber++;
    EXPECT_FALSE(SameVolumeIdentity(fixed, next));
    next = fixed;
    next.rootPath = L"C:\\Mount\\";
    EXPECT_FALSE(SameVolumeIdentity(fixed, next));
}

TEST(VolumeManagerTest, HandlesLateMountQueryRemoveHandleReleaseFailedEjectAndSerialSwap)
{
    const TempDirGuard tmp(L"hotplug");
    const std::filesystem::path volADir = tmp.dir / L"volA";
    const std::filesystem::path volBDir = tmp.dir / L"volB";
    const std::filesystem::path volBRelocated = tmp.dir / L"volB_moved";
    const std::filesystem::path volCDir = tmp.dir / L"volC";
    WriteTextFile(volADir / L"alpha_fixed.txt", "fixed");
    WriteTextFile(volBDir / L"usb_photo.png", "usb-b");
    WriteTextFile(volCDir / L"usb_swapped.md", "usb-c");

    std::mutex enumMutex;
    std::vector<VolumeInfo> mounted;
    mounted.push_back(VolumeInfo{L'V', volADir.wstring(), L"exFAT", 0x1001u, false, true, false});

    VolumeManagerConfig cfg;
    cfg.useCache = false;
    cfg.allowCreateJournal = false;
    cfg.backgroundIoPriority = false;
    cfg.trimWorkingSetWhenReady = false;
    cfg.enableDeviceNotifications = false;
    cfg.volumeEnumerator = [&enumMutex, &mounted]() {
        std::lock_guard lock(enumMutex);
        return mounted;
    };

    VolumeManager mgr(std::move(cfg));
    mgr.Start();

    QueryContext qctx;
    qctx.enforcePrivacy = false;

    auto waitUntil = [](const std::function<bool()>& pred, DWORD timeoutMs = 5000) {
        const HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        const ULONGLONG deadline = GetTickCount64() + timeoutMs;
        bool ok = false;
        while (GetTickCount64() < deadline) {
            if (pred()) {
                ok = true;
                break;
            }
            if (ev != nullptr)
                WaitForSingleObject(ev, 20);
        }
        if (ev != nullptr)
            CloseHandle(ev);
        return ok;
    };

    // 1. Initial volume V: is indexed and searchable.
    ASSERT_TRUE(waitUntil([&] { return mgr.GetStatus().state == IndexerState::Ready && mgr.Query(L"alpha_fixed", 10, qctx).items.size() == 1u; }));
    EXPECT_EQ(mgr.GetStatus().volumes, 1u);

    // 2. Late-mounted removable exFAT volume U: arrives dynamically.
    {
        std::lock_guard lock(enumMutex);
        mounted.push_back(VolumeInfo{L'U', volBDir.wstring(), L"exFAT", 0x2002u, false, false, true});
    }
    mgr.NotifyVolumeArrival();
    ASSERT_TRUE(waitUntil([&] { return mgr.GetStatus().volumes == 2u && mgr.Query(L"usb_photo", 10, qctx).items.size() == 1u; }));

    // 3. Query-remove on U: MUST detach immediately and close its ReadDirectoryChangesW handle before returning.
    mgr.NotifyVolumeQueryRemove(L'U');
    EXPECT_EQ(mgr.GetStatus().volumes, 1u);
    EXPECT_TRUE(mgr.Query(L"usb_photo", 10, qctx).items.empty());
    // Kernel-level proof: moving the watched directory fails with sharing violation if any handle stayed open.
    ASSERT_TRUE(MoveFileW(volBDir.c_str(), volBRelocated.c_str())) << "Handle still open on volBDir, err=" << GetLastError();
    ASSERT_TRUE(MoveFileW(volBRelocated.c_str(), volBDir.c_str())) << "Restore failed, err=" << GetLastError();

    // 4. Another app vetoed eject -> QueryRemoveFailed re-attaches U: cleanly.
    mgr.NotifyVolumeQueryRemoveFailed(L'U');
    ASSERT_TRUE(waitUntil([&] { return mgr.GetStatus().volumes == 2u && mgr.Query(L"usb_photo", 10, qctx).items.size() == 1u; }));

    // 5. Swapping a different USB drive (new serial 0x3003) onto the same drive letter U: replaces the index.
    {
        std::lock_guard lock(enumMutex);
        mounted[1] = VolumeInfo{L'U', volCDir.wstring(), L"exFAT", 0x3003u, false, false, true};
    }
    mgr.NotifyVolumeArrival();
    ASSERT_TRUE(waitUntil([&] { return mgr.Query(L"usb_swapped", 10, qctx).items.size() == 1u && mgr.Query(L"usb_photo", 10, qctx).items.empty(); }));

    // 6. Unmount U: removes it cleanly while V: stays online.
    {
        std::lock_guard lock(enumMutex);
        mounted.pop_back();
    }
    mgr.NotifyVolumeRemoved(L'U');
    ASSERT_TRUE(waitUntil([&] { return mgr.GetStatus().volumes == 1u && mgr.Query(L"usb_swapped", 10, qctx).items.empty(); }));
    EXPECT_EQ(mgr.Query(L"alpha_fixed", 10, qctx).items.size(), 1u);

    mgr.Stop();

    // 7. Verify CM_Register_Notification registers cleanly for both volume interface and real directory handles.
    VolumeInterfaceWatch ifaceWatch;
    EXPECT_TRUE(ifaceWatch.Start([](bool /*arrival*/) {}));
    ifaceWatch.Stop();

    HANDLE stopEv = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ASSERT_NE(stopEv, nullptr);
    {
        DeviceHandleWatch handleWatch;
        HANDLE dir = CreateFileW(volADir.c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                 FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        ASSERT_NE(dir, INVALID_HANDLE_VALUE);
        EXPECT_TRUE(handleWatch.Start(dir, stopEv));
        CloseHandle(dir);
        handleWatch.NotifyHandleClosed();
        handleWatch.Stop();
    }
    CloseHandle(stopEv);
}

} // namespace
