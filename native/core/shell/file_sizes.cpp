// Background recursive size calculation (cloud-safe, 10,000-entry cap) and KB/MB/GB formatting.
#include "shell/file_sizes.h"

#include "localization.h"
#include "posted.h"

#include <array>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <thread>

namespace atrium::file_sizes {

namespace {

uint64_t CombineSize(DWORD high, DWORD low) { return (static_cast<uint64_t>(high) << 32) | static_cast<uint64_t>(low); }

bool IsDirectorySymlinkOrJunction(const WIN32_FIND_DATAW& fd)
{
    return (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 && (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 &&
           (fd.dwReserved0 == IO_REPARSE_TAG_SYMLINK || fd.dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT);
}

bool IsCancelled(const std::atomic<uint64_t>* generation, uint64_t expectedGeneration)
{
    return generation != nullptr && generation->load(std::memory_order_acquire) != expectedGeneration;
}

bool ScanDirectory(std::wstring dir, EntryBudget& budget, std::deque<std::wstring>& pendingDirs, const std::atomic<uint64_t>* generation,
                   uint64_t expectedGeneration, bool& cancelled)
{
    while (dir.size() > 3 && (dir.back() == L'\\' || dir.back() == L'/'))
        dir.pop_back();
    if (dir.empty())
        return true;

    const std::wstring pattern = (dir.back() == L'\\' || dir.back() == L'/') ? (dir + L"*") : (dir + L"\\*");
    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (find == INVALID_HANDLE_VALUE)
        return true;

    bool keepGoing = true;
    do {
        if (IsCancelled(generation, expectedGeneration)) {
            cancelled = true;
            keepGoing = false;
            break;
        }
        const std::wstring_view name(fd.cFileName);
        if (name == L"." || name == L".." || ShouldSkipAttributes(fd.dwFileAttributes))
            continue;
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            keepGoing = budget.TryAdd(CombineSize(fd.nFileSizeHigh, fd.nFileSizeLow));
            continue;
        }
        if (IsDirectorySymlinkOrJunction(fd))
            continue;
        if (!budget.TryAdd(0)) {
            keepGoing = false;
            break;
        }
        const std::wstring child = (dir.back() == L'\\' || dir.back() == L'/') ? (dir + std::wstring(name)) : (dir + L"\\" + std::wstring(name));
        pendingDirs.push_back(child);
    } while (keepGoing && FindNextFileW(find, &fd) != FALSE);
    FindClose(find);
    return keepGoing;
}

bool EnumerateDirectoryTree(const std::wstring& rootDir, EntryBudget& budget, const std::atomic<uint64_t>* generation, uint64_t expectedGeneration,
                            bool& cancelled)
{
    std::deque<std::wstring> dirs;
    dirs.push_back(rootDir);

    while (!dirs.empty()) {
        if (IsCancelled(generation, expectedGeneration)) {
            cancelled = true;
            return false;
        }
        std::wstring dir = std::move(dirs.front());
        dirs.pop_front();
        if (!ScanDirectory(std::move(dir), budget, dirs, generation, expectedGeneration, cancelled))
            return false;
    }
    return true;
}

} // namespace

bool EntryBudget::TryAdd(uint64_t entryBytes)
{
    if (entries >= maxEntries) {
        approximate = true;
        return false;
    }
    ++entries;
    bytes += entryBytes;
    return true;
}

bool ShouldSkipAttributes(DWORD attributes) { return attributes == INVALID_FILE_ATTRIBUTES || (attributes & kCloudOrOfflineAttributes) != 0; }

std::wstring FormatSize(uint64_t bytes, bool approximate)
{
    constexpr double kKb = 1024.0;
    constexpr double kMb = 1024.0 * 1024.0;
    constexpr double kGb = 1024.0 * 1024.0 * 1024.0;
    std::array<wchar_t, 64> buf{};
    const double val = static_cast<double>(bytes);
    if (val < kMb)
        swprintf_s(buf.data(), buf.size(), L"%.1f KB", val / kKb);
    else if (val < kGb)
        swprintf_s(buf.data(), buf.size(), L"%.1f MB", val / kMb);
    else
        swprintf_s(buf.data(), buf.size(), L"%.1f GB", val / kGb);

    if (!approximate)
        return buf.data();
    return TrFormat(L"About %s", buf.data());
}

SizeEstimate MeasurePaths(std::span<const std::wstring> paths, size_t maxEntries, const std::atomic<uint64_t>* generation, uint64_t expectedGeneration,
                          bool* cancelledOut)
{
    EntryBudget budget{0, 0, maxEntries, false};
    bool cancelled = false;

    for (const std::wstring& path : paths) {
        if (IsCancelled(generation, expectedGeneration)) {
            cancelled = true;
            break;
        }
        if (path.empty())
            continue;
        WIN32_FILE_ATTRIBUTE_DATA fa{};
        if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa) || ShouldSkipAttributes(fa.dwFileAttributes))
            continue;
        if ((fa.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            if (!budget.TryAdd(0))
                break;
            if (!EnumerateDirectoryTree(path, budget, generation, expectedGeneration, cancelled))
                break;
        } else {
            if (!budget.TryAdd(CombineSize(fa.nFileSizeHigh, fa.nFileSizeLow)))
                break;
        }
    }

    if (cancelledOut)
        *cancelledOut = cancelled;
    return {budget.bytes, budget.approximate, budget.entries};
}

struct SizeCalculator::Impl {
    HWND notify = nullptr;
    UINT readyMsg = 0;
    std::atomic<uint64_t> latestGen{0};
    std::mutex mu;
    std::condition_variable cv;
    bool stop = false;
    bool hasPending = false;
    uint64_t pendingGen = 0;
    std::vector<std::wstring> pendingPaths;
    std::thread thread;

    Impl(HWND hwnd, UINT msg) : notify(hwnd), readyMsg(msg)
    {
        thread = std::thread([this] { Run(); });
    }

    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;
    ~Impl()
    {
        latestGen.fetch_add(1, std::memory_order_acq_rel);
        {
            std::lock_guard lock(mu);
            stop = true;
            hasPending = false;
            pendingPaths.clear();
        }
        cv.notify_all();
        if (thread.joinable())
            thread.join();
    }

    uint64_t Enqueue(std::vector<std::wstring> paths)
    {
        const uint64_t gen = latestGen.fetch_add(1, std::memory_order_acq_rel) + 1;
        {
            std::lock_guard lock(mu);
            pendingPaths = std::move(paths);
            pendingGen = gen;
            hasPending = true;
        }
        cv.notify_one();
        return gen;
    }

    void CancelPending()
    {
        latestGen.fetch_add(1, std::memory_order_acq_rel);
        std::lock_guard lock(mu);
        hasPending = false;
        pendingPaths.clear();
    }

    void Run()
    {
        for (;;) {
            std::vector<std::wstring> paths;
            uint64_t gen = 0;
            {
                std::unique_lock lock(mu);
                cv.wait(lock, [this] { return stop || hasPending; });
                if (stop)
                    break;
                paths = std::move(pendingPaths);
                gen = pendingGen;
                hasPending = false;
            }
            bool cancelled = false;
            const SizeEstimate est = MeasurePaths(paths, kMaxEntries, &latestGen, gen, &cancelled);
            if (cancelled || stop || latestGen.load(std::memory_order_acquire) != gen)
                continue;
            if (notify)
                PostOwned(notify, readyMsg, 0, std::make_unique<SizeResult>(SizeResult{gen, est.bytes, est.approximate}));
        }
    }
};

SizeCalculator::SizeCalculator(HWND notify, UINT readyMsg) : impl_(std::make_unique<Impl>(notify, readyMsg)) {}

SizeCalculator::~SizeCalculator() = default;

uint64_t SizeCalculator::Request(std::vector<std::wstring> paths) { return impl_->Enqueue(std::move(paths)); }

void SizeCalculator::Cancel() { impl_->CancelPending(); }

} // namespace atrium::file_sizes
