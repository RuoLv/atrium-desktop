// Read-only NTFS indexing and query latency benchmark (supports elevated real volumes and --synthetic mode).
#include "ntfs_volume.h"
#include "query.h"
#include "volume_store.h"

#include <windows.h>
#include <psapi.h>
#include <userenv.h>

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace atrium::index;

constexpr wchar_t kSyntheticUser[] = L"Benchmark";
FILE* g_outFile = stdout;

void PrintUtf8(const wchar_t* fmt, ...)
{
    wchar_t wide[2048];
    va_list args;
    va_start(args, fmt);
    _vsnwprintf_s(wide, _TRUNCATE, fmt, args);
    va_end(args);

    const int wideLen = static_cast<int>(wcslen(wide));
    if (wideLen <= 0)
        return;
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide, wideLen, nullptr, 0, nullptr, nullptr);
    if (bytes <= 0)
        return;
    std::string utf8(static_cast<size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide, wideLen, utf8.data(), bytes, nullptr, nullptr);
    std::fwrite(utf8.data(), 1, utf8.size(), g_outFile);
}

uint64_t GetPrivateBytes()
{
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (!GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc)))
        return 0;
    return static_cast<uint64_t>(pmc.PrivateUsage);
}

std::wstring CurrentUserProfileDir()
{
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        return {};
    DWORD len = 0;
    GetUserProfileDirectoryW(token, nullptr, &len);
    std::wstring path;
    if (len > 0) {
        path.resize(len);
        if (GetUserProfileDirectoryW(token, path.data(), &len)) {
            while (!path.empty() && path.back() == L'\0')
                path.pop_back();
        } else {
            path.clear();
        }
    }
    CloseHandle(token);
    return path;
}

void PopulateSyntheticVolume(VolumeStore& store, size_t count)
{
    constexpr uint64_t kRoot = 5;
    store.Reset(L"C:", kRoot, 0x51577E71);
    store.Reserve(count + 200);
    store.Upsert(10, kRoot, L"Windows", kFlagFolder);
    store.Upsert(11, 10, L"System32", kFlagFolder);
    store.Upsert(12, 11, L"kernel32.dll", 0);
    store.Upsert(13, 10, L"WinSxS", kFlagFolder);
    store.Upsert(14, 13, L"amd64_microsoft-windows", kFlagFolder);
    store.Upsert(15, 14, L"kernel32.dll", 0);
    store.Upsert(20, kRoot, L"Users", kFlagFolder);
    store.Upsert(21, 20, kSyntheticUser, kFlagFolder);
    store.Upsert(22, 21, L"Documents", kFlagFolder);
    store.Upsert(23, 22, L"2026年度报告.docx", 0);
    store.Upsert(24, 21, L"Pictures", kFlagFolder);
    store.Upsert(25, 24, L"screenshot.png", 0);

    const std::vector<std::wstring_view> exts = {L".dll", L".exe", L".png", L".docx", L".txt", L".cpp", L".h", L".json", L".obj", L".log"};
    constexpr uint64_t kDirCount = 1000;
    for (uint64_t d = 0; d < kDirCount; ++d)
        store.Upsert(100 + d, (d % 4 == 0) ? 22 : 11, L"folder_" + std::to_wstring(d), kFlagFolder);
    for (size_t i = 0; i < count; ++i) {
        const uint64_t parent = 100 + (i % kDirCount);
        const std::wstring name = L"item_" + std::to_wstring(i) + std::wstring(exts[i % exts.size()]);
        store.Upsert(10000 + i, parent, name, 0);
    }
    store.ShrinkToFit();
}

bool RunQueries(const std::vector<const VolumeStore*>& stores, bool synthetic, bool& slow)
{
    bool passed = true;
    QueryContext ctx;
    ctx.profilesRootDir = L"C:\\Users";
    // The synthetic documents belong to the fixture user, regardless of the runner's account.
    ctx.userProfileDir = synthetic ? ctx.profilesRootDir + L"\\" + kSyntheticUser : CurrentUserProfileDir();
    ctx.maxResults = 50;

    struct Query {
        const wchar_t* text;
        uint64_t matches;
        const wchar_t* metric;
    };
    constexpr Query kQueries[] = {
        {L"kernel32", 2, L"kernel32"}, {L"dll", 100002, L"dll"}, {L"报告", 1, L"unicode"}, {L"\\Users\\ docx", 1, L"path"}, {L"ext:png", 100001, L"png"}};
    for (const auto& [q, expected, metric] : kQueries) {
        const ParsedQuery pq = ParseQuery(q);
        // Cold run
        const auto t0 = std::chrono::steady_clock::now();
        SearchResult res = ExecuteQuery(stores, pq, ctx);
        const auto t1 = std::chrono::steady_clock::now();
        const double coldMs = std::chrono::duration<double, std::milli>(t1 - t0).count();

        // Warm runs (5 iterations, median)
        std::vector<double> samples;
        samples.reserve(5);
        for (int iter = 0; iter < 5; ++iter) {
            const auto s0 = std::chrono::steady_clock::now();
            res = ExecuteQuery(stores, pq, ctx);
            const auto s1 = std::chrono::steady_clock::now();
            samples.push_back(std::chrono::duration<double, std::milli>(s1 - s0).count());
        }
        std::ranges::sort(samples);
        const double medianMs = samples[samples.size() / 2];

        double statMs = 0.0;
        if (synthetic) {
            if (res.totalMatches != expected || res.items.empty()) {
                PrintUtf8(L"\nQuery: \"%ls\" expected %llu synthetic matches and a nonempty result page\n", q, static_cast<unsigned long long>(expected));
                passed = false;
            }
            PrintUtf8(L"Metric index_%ls_ms=%.5f\n", metric, medianMs);
            slow |= medianMs > 75.0;
        } else {
            const auto st0 = std::chrono::steady_clock::now();
            PopulateLazyMetadata(res.items, 50);
            const auto st1 = std::chrono::steady_clock::now();
            statMs = std::chrono::duration<double, std::milli>(st1 - st0).count();
        }

        PrintUtf8(L"\nQuery: \"%ls\"  matches=%llu  returned=%zu  cold=%.2f ms  median=%.2f ms  lazyStat50=%.2f ms\n", q,
                  static_cast<unsigned long long>(res.totalMatches), res.items.size(), coldMs, medianMs, statMs);
        const size_t show = std::min<size_t>(res.items.size(), 5);
        for (size_t i = 0; i < show; ++i) {
            PrintUtf8(L"  [%zu] score=%d %ls%ls (size=%llu)\n", i + 1, res.items[i].score, res.items[i].folder ? L"[D] " : L"    ", res.items[i].path.c_str(),
                      static_cast<unsigned long long>(res.items[i].size));
        }
    }
    return passed;
}

int RunSynthetic(bool check)
{
    bool slow = false;
    const uint64_t memBefore = GetPrivateBytes();
    PrintUtf8(L"Mode: synthetic (1,000,000 records)\n");
    const auto t0 = std::chrono::steady_clock::now();
    VolumeStore store;
    PopulateSyntheticVolume(store, 1000000);
    const auto t1 = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    const uint64_t memAfter = GetPrivateBytes();
    const uint64_t delta = memAfter > memBefore ? (memAfter - memBefore) : 0;
    PrintUtf8(L"Synthetic index: %zu records in %.1f ms | store=%.2f MB (%.1f B/file) | privateDelta=%.2f MB (%.1f B/file)\n", store.Size(), ms,
              static_cast<double>(store.MemoryBytes()) / (1024.0 * 1024.0), static_cast<double>(store.MemoryBytes()) / static_cast<double>(store.Size()),
              static_cast<double>(delta) / (1024.0 * 1024.0), static_cast<double>(delta) / static_cast<double>(store.Size()));
    const std::vector<const VolumeStore*> ptrs = {&store};
    PrintUtf8(L"Metric index_build_ms=%.5f\nMetric index_bytes_per_file=%.3f\nMetric index_private_mib=%.3f\n", ms,
              static_cast<double>(store.MemoryBytes()) / static_cast<double>(store.Size()), static_cast<double>(delta) / (1024.0 * 1024.0));
    const bool queriesPassed = RunQueries(ptrs, true, slow);
    // Timing failures can be remeasured. Invalid matches and storage costs cannot.
    if (check && (!queriesPassed || store.Size() < 1000000 || store.MemoryBytes() > 56 * store.Size()))
        return 1;
    return check && slow ? 2 : 0;
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
    SetConsoleOutputCP(CP_UTF8);
    bool synthetic = false, check = false, slow = false;
    wchar_t singleDrive = 0;
    std::wstring outPath;
    for (int i = 1; i < argc; ++i) {
        const std::wstring_view arg(argv[i]);
        if (arg == L"--check-synthetic") {
            synthetic = true;
            check = true;
        } else if (arg == L"--synthetic")
            synthetic = true;
        else if (arg == L"--out" && i + 1 < argc)
            outPath = argv[++i];
        else if (arg.size() == 2 && arg[1] == L':')
            singleDrive = arg[0];
    }

    FILE* openedOut = nullptr;
    if (!outPath.empty()) {
        if (_wfopen_s(&openedOut, outPath.c_str(), L"wb") == 0 && openedOut != nullptr)
            g_outFile = openedOut;
    }

    if (synthetic) {
        const int status = RunSynthetic(check);
        if (openedOut)
            std::fclose(openedOut);
        return status;
    }

    const uint64_t memBefore = GetPrivateBytes();
    std::vector<std::unique_ptr<VolumeStore>> ownedStores;
    if (!IsProcessElevated()) {
        PrintUtf8(L"Not elevated: cannot open NTFS volumes read-only. Re-run elevated or pass --synthetic.\n");
        if (openedOut)
            std::fclose(openedOut);
        return 2;
    }

    const std::vector<VolumeInfo> volumes = EnumerateFixedVolumes();
    const auto totalStart = std::chrono::steady_clock::now();
    size_t totalRecords = 0;
    size_t totalStoreBytes = 0;

    for (const VolumeInfo& v : volumes) {
        if (!v.isNtfs)
            continue;
        if (singleDrive != 0 && FoldChar(v.driveLetter) != FoldChar(singleDrive))
            continue;
        auto store = std::make_unique<VolumeStore>();
        NtfsEnumOptions opts;
        opts.allowCreateJournal = false;
        const auto t0 = std::chrono::steady_clock::now();
        const NtfsEnumResult res = EnumerateNtfsVolume(v.driveLetter, *store, opts);
        const auto t1 = std::chrono::steady_clock::now();
        const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        if (!res.ok) {
            PrintUtf8(L"Volume %lc: FAILED (win32Error=%lu)\n", v.driveLetter, res.win32Error);
            continue;
        }
        const size_t n = store->Size();
        const size_t bytes = store->MemoryBytes();
        totalRecords += n;
        totalStoreBytes += bytes;
        PrintUtf8(L"Volume %lc: (serial=%08X, %ls) records=%zu time=%.1f ms store=%.2f MB (%.1f B/file) journalId=0x%llX nextUsn=%lld\n", v.driveLetter,
                  res.volumeSerial, v.fileSystem.c_str(), n, ms, static_cast<double>(bytes) / (1024.0 * 1024.0),
                  n > 0 ? static_cast<double>(bytes) / static_cast<double>(n) : 0.0, static_cast<unsigned long long>(res.journal.journalId),
                  static_cast<long long>(res.journal.nextUsn));
        ownedStores.push_back(std::move(store));
    }

    const auto totalEnd = std::chrono::steady_clock::now();
    const double totalMs = std::chrono::duration<double, std::milli>(totalEnd - totalStart).count();
    const uint64_t memAfter = GetPrivateBytes();
    const uint64_t delta = memAfter > memBefore ? (memAfter - memBefore) : 0;

    PrintUtf8(L"\nTOTAL: volumes=%zu records=%zu indexTime=%.1f ms | store=%.2f MB (%.1f B/file) | privateBytes=%.2f MB (delta=%.2f MB, %.1f B/file)\n",
              ownedStores.size(), totalRecords, totalMs, static_cast<double>(totalStoreBytes) / (1024.0 * 1024.0),
              totalRecords > 0 ? static_cast<double>(totalStoreBytes) / static_cast<double>(totalRecords) : 0.0,
              static_cast<double>(memAfter) / (1024.0 * 1024.0), static_cast<double>(delta) / (1024.0 * 1024.0),
              totalRecords > 0 ? static_cast<double>(delta) / static_cast<double>(totalRecords) : 0.0);

    std::vector<const VolumeStore*> ptrs;
    ptrs.reserve(ownedStores.size());
    for (const auto& s : ownedStores)
        ptrs.push_back(s.get());
    RunQueries(ptrs, synthetic, slow);
    if (openedOut)
        std::fclose(openedOut);
    return 0;
}
