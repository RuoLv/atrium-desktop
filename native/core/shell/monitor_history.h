// Compact history for the menu bar's network and CPU/GPU/RAM monitor cards: one-second live samples
// for the last minute (real-time, not persisted) and closed ten-second buckets for the last hour,
// appended to a small text file and never changed afterwards. The ten, thirty and sixty minute views
// aggregate only closed buckets on read, so their points do not drift between paints. It is fed from
// the monitors' existing one-second samples on the UI thread and owns no timers or threads.
#pragma once

#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace atrium {

enum class MonitorRange { OneMinute, TenMinutes, ThirtyMinutes, OneHour };

constexpr int MonitorRangeSeconds(MonitorRange range)
{
    switch (range) {
    case MonitorRange::OneMinute: return 60;
    case MonitorRange::TenMinutes: return 600;
    case MonitorRange::ThirtyMinutes: return 1800;
    case MonitorRange::OneHour: return 3600;
    }
    return 60;
}

constexpr int MonitorHistoryPoints = 60;

struct NetworkHistoryPoint {
    long long time = 0; // unix seconds, centre of the bucket
    double down = 0, up = 0; // bytes/s
    bool valid = false;
};

struct SystemHistoryPoint {
    long long time = 0;
    double cpu = 0, gpu = -1, ram = 0; // percent; gpu is quiet NaN when no GPU reading fell in the bucket
    bool valid = false;
};

struct NetworkHistorySummary {
    double downNow = 0, upNow = 0;
    double downAvg = 0, upAvg = 0;
    double downPeak = 0, upPeak = 0;
    bool any = false;
};

struct SystemHistorySummary {
    double cpuNow = 0, gpuNow = -1, ramNow = 0;
    double cpuAvg = 0, gpuAvg = -1, ramAvg = 0;
    double cpuPeak = 0, gpuPeak = -1, ramPeak = 0;
    bool any = false;
    bool gpuAny = false;
};

struct NetworkHistorySeries {
    long long start = 0, end = 0;
    std::vector<NetworkHistoryPoint> points;
};

struct SystemHistorySeries {
    long long start = 0, end = 0;
    std::vector<SystemHistoryPoint> points;
};

class MonitorHistory {
public:
    // Loads the persisted closed buckets from `path` (trimming to the last hour) and appends future
    // closed buckets there. An empty path keeps everything in memory only.
    void SetStoragePath(const std::wstring& path);

    // One call per existing monitor sample, in time order, on the UI thread. `unixSeconds` 0 means now.
    void RecordNetwork(double downBps, double upBps, long long unixSeconds = 0);
    void RecordSystem(int cpuPercent, int gpuPercent, int ramPercent, long long unixSeconds = 0);

    NetworkHistorySeries NetworkSeries(MonitorRange range, long long now = 0) const;
    SystemHistorySeries SystemSeries(MonitorRange range, long long now = 0) const;
    NetworkHistorySummary NetworkSummary(MonitorRange range, long long now = 0) const;
    SystemHistorySummary SystemSummary(MonitorRange range, long long now = 0) const;

private:
    static constexpr int kBucketSeconds = 10;
    static constexpr size_t kRecentCapacity = MonitorHistoryPoints;
    static constexpr size_t kBucketCapacity = 400;

    struct NetworkSample {
        long long time = 0;
        float down = 0, up = 0;
    };
    struct SystemSample {
        long long time = 0;
        int8_t cpu = 0, gpu = -1, ram = 0;
    };
    struct NetworkBucket {
        long long start = 0; // unix seconds, aligned to 10 s
        float downAvg = 0, upAvg = 0, downPeak = 0, upPeak = 0;
        int samples = 0;
    };
    struct SystemBucket {
        long long start = 0;
        int8_t cpuAvg = 0, gpuAvg = -1, ramAvg = 0;
        int8_t cpuPeak = 0, gpuPeak = -1, ramPeak = 0;
        int samples = 0, gpuSamples = 0;
    };
    struct NetworkAcc {
        long long start = 0;
        double downSum = 0, upSum = 0;
        float downPeak = 0, upPeak = 0;
        int samples = 0;
    };
    struct SystemAcc {
        long long start = 0;
        int cpuSum = 0, ramSum = 0, gpuSum = 0;
        int cpuPeak = 0, ramPeak = 0, gpuPeak = -1;
        int samples = 0, gpuSamples = 0;
    };

    void CloseNetworkBucket();
    void CloseSystemBucket();
    void AppendRecord(const std::string& line);
    void WriteAllRecords();
    void TrimBuckets();

    std::wstring storagePath_;
    int fileLines_ = 0;
    std::deque<NetworkSample> netRecent_;
    std::deque<SystemSample> sysRecent_;
    std::deque<NetworkBucket> netBuckets_;
    std::deque<SystemBucket> sysBuckets_;
    NetworkAcc netCurrent_;
    SystemAcc sysCurrent_;
    bool netHasCurrent_ = false;
    bool sysHasCurrent_ = false;
};

} // namespace atrium
