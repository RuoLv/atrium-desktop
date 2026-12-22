// Background recursive file/folder size calculation and human-readable size formatting (DESIGN.md §17).
#pragma once

#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace atrium::file_sizes {

inline constexpr size_t kMaxEntries = 10'000;
inline constexpr DWORD kCloudOrOfflineAttributes = FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS | FILE_ATTRIBUTE_RECALL_ON_OPEN;

struct SizeEstimate {
    uint64_t bytes = 0;
    bool approximate = false;
    size_t entriesVisited = 0;
};

struct SizeResult {
    uint64_t requestId = 0;
    uint64_t bytes = 0;
    bool approximate = false;
};

// Pure helpers (unit-tested).
struct EntryBudget {
    uint64_t bytes = 0;
    size_t entries = 0;
    size_t maxEntries = kMaxEntries;
    bool approximate = false;

    bool TryAdd(uint64_t entryBytes);
};

bool ShouldSkipAttributes(DWORD attributes);
std::wstring FormatSize(uint64_t bytes, bool approximate = false);

// Synchronously measures total bytes across `paths` (folders recursive), skipping missing paths and
// cloud/offline files without hydrating them, stopping once `maxEntries` is exceeded.
SizeEstimate MeasurePaths(std::span<const std::wstring> paths, size_t maxEntries = kMaxEntries, const std::atomic<uint64_t>* generation = nullptr,
                          uint64_t expectedGeneration = 0, bool* cancelledOut = nullptr);

// Cancellable single-worker calculator that posts TakePosted<SizeResult>(lParam) on completion.
class SizeCalculator {
public:
    SizeCalculator(HWND notify, UINT readyMsg);
    ~SizeCalculator();
    SizeCalculator(const SizeCalculator&) = delete;
    SizeCalculator& operator=(const SizeCalculator&) = delete;

    uint64_t Request(std::vector<std::wstring> paths);
    void Cancel();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace atrium::file_sizes
