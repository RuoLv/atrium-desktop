#include "shell/monitor_history.h"

#include <algorithm>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>

namespace atrium {

namespace {

constexpr double kNoValue = std::numeric_limits<double>::quiet_NaN();

long long NowSeconds() { return static_cast<long long>(std::time(nullptr)); }

int ClampPercent(int value) { return std::clamp(value, 0, 100); }

int8_t Percent8(int value) { return int8_t(ClampPercent(value)); }

long long AlignDown(long long value, long long width) { return value >= 0 ? value - value % width : value; }

struct Window {
    long long start = 0, end = 0;
    long long width = 0; // seconds per displayed point
    bool live = false; // the one-minute view reads real-time samples instead of closed buckets
};

Window RangeWindow(MonitorRange range, long long latestClosedEnd, long long now)
{
    Window w;
    if (range == MonitorRange::OneMinute) {
        w.live = true;
        w.width = 1;
        w.end = latestClosedEnd > 0 ? latestClosedEnd : now;
        w.start = w.end - (MonitorHistoryPoints - 1);
        return w;
    }
    w.width = range == MonitorRange::TenMinutes ? 10 : range == MonitorRange::ThirtyMinutes ? 30 : 60;
    const long long base = latestClosedEnd > 0 ? latestClosedEnd : now;
    w.end = AlignDown(base, w.width);
    w.start = w.end - long long(MonitorHistoryPoints) * w.width;
    return w;
}

} // namespace

void MonitorHistory::SetStoragePath(const std::wstring& path)
{
    storagePath_ = path;
    fileLines_ = 0;
    netBuckets_.clear();
    sysBuckets_.clear();
    if (storagePath_.empty())
        return;
    std::ifstream in{std::filesystem::path(storagePath_)};
    if (in) {
        std::string line;
        while (std::getline(in, line)) {
            std::istringstream fields(line);
            char kind = 0;
            long long start = 0;
            if (!(fields >> kind >> start) || start <= 0 || start % kBucketSeconds != 0)
                continue;
            if (kind == 'N') {
                long long downAvg = 0, upAvg = 0, downPeak = 0, upPeak = 0;
                int samples = 0;
                if (!(fields >> downAvg >> upAvg >> downPeak >> upPeak >> samples) || samples <= 0)
                    continue;
                if (!netBuckets_.empty() && netBuckets_.back().start >= start)
                    continue;
                NetworkBucket b;
                b.start = start;
                b.downAvg = float(std::max(0LL, downAvg));
                b.upAvg = float(std::max(0LL, upAvg));
                b.downPeak = float(std::max(0LL, downPeak));
                b.upPeak = float(std::max(0LL, upPeak));
                b.samples = samples;
                netBuckets_.push_back(b);
            } else if (kind == 'S') {
                long long cpuAvg = 0, cpuPeak = 0, gpuAvg = -1, gpuPeak = -1, ramAvg = 0, ramPeak = 0;
                int samples = 0, gpuSamples = 0;
                if (!(fields >> cpuAvg >> cpuPeak >> gpuAvg >> gpuPeak >> ramAvg >> ramPeak >> samples >> gpuSamples) || samples <= 0)
                    continue;
                if (!sysBuckets_.empty() && sysBuckets_.back().start >= start)
                    continue;
                SystemBucket b;
                b.start = start;
                b.cpuAvg = Percent8(int(cpuAvg));
                b.cpuPeak = Percent8(int(cpuPeak));
                b.ramAvg = Percent8(int(ramAvg));
                b.ramPeak = Percent8(int(ramPeak));
                b.gpuAvg = gpuSamples > 0 && gpuAvg >= 0 ? Percent8(int(gpuAvg)) : int8_t(-1);
                b.gpuPeak = gpuSamples > 0 && gpuPeak >= 0 ? Percent8(int(gpuPeak)) : int8_t(-1);
                b.samples = samples;
                b.gpuSamples = std::max(0, gpuSamples);
                sysBuckets_.push_back(b);
            }
        }
    }
    while (netBuckets_.size() > kBucketCapacity)
        netBuckets_.pop_front();
    while (sysBuckets_.size() > kBucketCapacity)
        sysBuckets_.pop_front();
    WriteAllRecords();
}

void MonitorHistory::AppendRecord(const std::string& line)
{
    if (storagePath_.empty())
        return;
    std::ofstream out(std::filesystem::path(storagePath_), std::ios::app);
    if (out) {
        out << line << '\n';
        if (out.good())
            ++fileLines_;
    }
    if (fileLines_ > 1200)
        WriteAllRecords();
}

void MonitorHistory::WriteAllRecords()
{
    if (storagePath_.empty())
        return;
    std::ofstream out(std::filesystem::path(storagePath_), std::ios::trunc);
    if (!out)
        return;
    int lines = 0;
    for (const NetworkBucket& b : netBuckets_) {
        out << "N " << b.start << ' ' << std::llround(b.downAvg) << ' ' << std::llround(b.upAvg) << ' ' << std::llround(b.downPeak) << ' '
            << std::llround(b.upPeak) << ' ' << b.samples << '\n';
        ++lines;
    }
    for (const SystemBucket& b : sysBuckets_) {
        out << "S " << b.start << ' ' << int(b.cpuAvg) << ' ' << int(b.cpuPeak) << ' ' << int(b.gpuAvg) << ' ' << int(b.gpuPeak) << ' ' << int(b.ramAvg) << ' '
            << int(b.ramPeak) << ' ' << b.samples << ' ' << b.gpuSamples << '\n';
        ++lines;
    }
    if (out.good())
        fileLines_ = lines;
}

void MonitorHistory::CloseNetworkBucket()
{
    if (netCurrent_.samples > 0) {
        const long long start = netCurrent_.start;
        if (netBuckets_.empty() || netBuckets_.back().start < start) {
            NetworkBucket done;
            done.start = start;
            done.downAvg = float(netCurrent_.downSum / netCurrent_.samples);
            done.upAvg = float(netCurrent_.upSum / netCurrent_.samples);
            done.downPeak = netCurrent_.downPeak;
            done.upPeak = netCurrent_.upPeak;
            done.samples = netCurrent_.samples;
            netBuckets_.push_back(done);
            while (netBuckets_.size() > kBucketCapacity)
                netBuckets_.pop_front();
            std::ostringstream line;
            line << "N " << done.start << ' ' << std::llround(done.downAvg) << ' ' << std::llround(done.upAvg) << ' ' << std::llround(done.downPeak) << ' '
                 << std::llround(done.upPeak) << ' ' << done.samples;
            AppendRecord(line.str());
        }
    }
    netCurrent_ = {};
    netHasCurrent_ = false;
}

void MonitorHistory::CloseSystemBucket()
{
    if (sysCurrent_.samples > 0) {
        const long long start = sysCurrent_.start;
        if (sysBuckets_.empty() || sysBuckets_.back().start < start) {
            SystemBucket done;
            done.start = start;
            done.samples = sysCurrent_.samples;
            done.gpuSamples = sysCurrent_.gpuSamples;
            done.cpuAvg = Percent8(int(std::lround(double(sysCurrent_.cpuSum) / sysCurrent_.samples)));
            done.ramAvg = Percent8(int(std::lround(double(sysCurrent_.ramSum) / sysCurrent_.samples)));
            done.cpuPeak = Percent8(sysCurrent_.cpuPeak);
            done.ramPeak = Percent8(sysCurrent_.ramPeak);
            if (sysCurrent_.gpuSamples > 0) {
                done.gpuAvg = Percent8(int(std::lround(double(sysCurrent_.gpuSum) / sysCurrent_.gpuSamples)));
                done.gpuPeak = Percent8(sysCurrent_.gpuPeak);
            }
            sysBuckets_.push_back(done);
            while (sysBuckets_.size() > kBucketCapacity)
                sysBuckets_.pop_front();
            std::ostringstream line;
            line << "S " << done.start << ' ' << int(done.cpuAvg) << ' ' << int(done.cpuPeak) << ' ' << int(done.gpuAvg) << ' ' << int(done.gpuPeak) << ' '
                 << int(done.ramAvg) << ' ' << int(done.ramPeak) << ' ' << done.samples << ' ' << done.gpuSamples;
            AppendRecord(line.str());
        }
    }
    sysCurrent_ = {};
    sysHasCurrent_ = false;
}

void MonitorHistory::RecordNetwork(double downBps, double upBps, long long unixSeconds)
{
    const long long t = unixSeconds > 0 ? unixSeconds : NowSeconds();
    if (!netRecent_.empty() && netRecent_.back().time >= t)
        return; // the same second again, or the clock moved back: keep the first sample
    const float down = float(std::isfinite(downBps) ? std::max(0.0, downBps) : 0.0);
    const float up = float(std::isfinite(upBps) ? std::max(0.0, upBps) : 0.0);
    netRecent_.push_back({t, down, up});
    if (netRecent_.size() > kRecentCapacity)
        netRecent_.pop_front();
    const long long start = AlignDown(t, kBucketSeconds);
    if (!netHasCurrent_ || netCurrent_.start != start) {
        if (netHasCurrent_)
            CloseNetworkBucket();
        netCurrent_ = {};
        netCurrent_.start = start;
        netHasCurrent_ = true;
    }
    netCurrent_.downSum += down;
    netCurrent_.upSum += up;
    netCurrent_.downPeak = std::max(netCurrent_.downPeak, down);
    netCurrent_.upPeak = std::max(netCurrent_.upPeak, up);
    netCurrent_.samples += 1;
}

void MonitorHistory::RecordSystem(int cpuPercent, int gpuPercent, int ramPercent, long long unixSeconds)
{
    const long long t = unixSeconds > 0 ? unixSeconds : NowSeconds();
    if (!sysRecent_.empty() && sysRecent_.back().time >= t)
        return;
    const int cpu = ClampPercent(cpuPercent);
    const int gpu = gpuPercent >= 0 ? ClampPercent(gpuPercent) : -1;
    const int ram = ClampPercent(ramPercent);
    sysRecent_.push_back({t, Percent8(cpu), gpu >= 0 ? Percent8(gpu) : int8_t(-1), Percent8(ram)});
    if (sysRecent_.size() > kRecentCapacity)
        sysRecent_.pop_front();
    const long long start = AlignDown(t, kBucketSeconds);
    if (!sysHasCurrent_ || sysCurrent_.start != start) {
        if (sysHasCurrent_)
            CloseSystemBucket();
        sysCurrent_ = {};
        sysCurrent_.start = start;
        sysHasCurrent_ = true;
    }
    sysCurrent_.cpuSum += cpu;
    sysCurrent_.ramSum += ram;
    sysCurrent_.cpuPeak = std::max(sysCurrent_.cpuPeak, cpu);
    sysCurrent_.ramPeak = std::max(sysCurrent_.ramPeak, ram);
    if (gpu >= 0) {
        sysCurrent_.gpuSum += gpu;
        sysCurrent_.gpuPeak = std::max(sysCurrent_.gpuPeak == -1 ? 0 : sysCurrent_.gpuPeak, gpu);
        sysCurrent_.gpuSamples += 1;
    }
    sysCurrent_.samples += 1;
}

NetworkHistorySeries MonitorHistory::NetworkSeries(MonitorRange range, long long now) const
{
    NetworkHistorySeries out;
    const long long latestSample = !netRecent_.empty() ? netRecent_.back().time : 0;
    const long long latestClosed = !netBuckets_.empty() ? netBuckets_.back().start + kBucketSeconds : 0;
    const Window w = RangeWindow(range, range == MonitorRange::OneMinute ? latestSample : latestClosed, now > 0 ? now : NowSeconds());
    out.start = w.start;
    out.end = w.end;
    out.points.resize(MonitorHistoryPoints);
    if (w.live) {
        for (int i = 0; i < MonitorHistoryPoints; ++i)
            out.points[size_t(i)].time = w.start + i;
        for (const NetworkSample& s : netRecent_) {
            if (s.time < w.start || s.time > w.end)
                continue;
            NetworkHistoryPoint& p = out.points[size_t(s.time - w.start)];
            if (p.valid)
                continue;
            p.valid = true;
            p.down = s.down;
            p.up = s.up;
        }
        return out;
    }
    for (int i = 0; i < MonitorHistoryPoints; ++i) {
        const long long groupStart = w.start + i * w.width;
        out.points[size_t(i)].time = groupStart + w.width / 2;
        double down = 0, up = 0;
        long long weight = 0;
        for (const NetworkBucket& b : netBuckets_) {
            if (b.start < groupStart || b.start >= groupStart + w.width || b.samples <= 0)
                continue;
            down += double(b.downAvg) * b.samples;
            up += double(b.upAvg) * b.samples;
            weight += b.samples;
        }
        if (weight > 0) {
            NetworkHistoryPoint& p = out.points[size_t(i)];
            p.valid = true;
            p.down = down / double(weight);
            p.up = up / double(weight);
        }
    }
    return out;
}

SystemHistorySeries MonitorHistory::SystemSeries(MonitorRange range, long long now) const
{
    SystemHistorySeries out;
    const long long latestSample = !sysRecent_.empty() ? sysRecent_.back().time : 0;
    const long long latestClosed = !sysBuckets_.empty() ? sysBuckets_.back().start + kBucketSeconds : 0;
    const Window w = RangeWindow(range, range == MonitorRange::OneMinute ? latestSample : latestClosed, now > 0 ? now : NowSeconds());
    out.start = w.start;
    out.end = w.end;
    out.points.resize(MonitorHistoryPoints);
    if (w.live) {
        for (int i = 0; i < MonitorHistoryPoints; ++i)
            out.points[size_t(i)].time = w.start + i;
        for (const SystemSample& s : sysRecent_) {
            if (s.time < w.start || s.time > w.end)
                continue;
            SystemHistoryPoint& p = out.points[size_t(s.time - w.start)];
            if (p.valid)
                continue;
            p.valid = true;
            p.cpu = s.cpu;
            p.gpu = s.gpu >= 0 ? double(s.gpu) : kNoValue;
            p.ram = s.ram;
        }
        return out;
    }
    for (int i = 0; i < MonitorHistoryPoints; ++i) {
        const long long groupStart = w.start + i * w.width;
        out.points[size_t(i)].time = groupStart + w.width / 2;
        double cpu = 0, gpu = 0, ram = 0;
        long long weight = 0, gpuWeight = 0;
        for (const SystemBucket& b : sysBuckets_) {
            if (b.start < groupStart || b.start >= groupStart + w.width || b.samples <= 0)
                continue;
            cpu += double(b.cpuAvg) * b.samples;
            ram += double(b.ramAvg) * b.samples;
            weight += b.samples;
            if (b.gpuSamples > 0 && b.gpuAvg >= 0) {
                gpu += double(b.gpuAvg) * b.gpuSamples;
                gpuWeight += b.gpuSamples;
            }
        }
        if (weight > 0) {
            SystemHistoryPoint& p = out.points[size_t(i)];
            p.valid = true;
            p.cpu = cpu / double(weight);
            p.ram = ram / double(weight);
            p.gpu = gpuWeight > 0 ? gpu / double(gpuWeight) : kNoValue;
        }
    }
    return out;
}

NetworkHistorySummary MonitorHistory::NetworkSummary(MonitorRange range, long long now) const
{
    NetworkHistorySummary out;
    if (!netRecent_.empty()) {
        out.downNow = netRecent_.back().down;
        out.upNow = netRecent_.back().up;
    } else if (netHasCurrent_ && netCurrent_.samples > 0) {
        out.downNow = netCurrent_.downSum / netCurrent_.samples;
        out.upNow = netCurrent_.upSum / netCurrent_.samples;
    }
    const long long latestSample = !netRecent_.empty() ? netRecent_.back().time : 0;
    const long long latestClosed = !netBuckets_.empty() ? netBuckets_.back().start + kBucketSeconds : 0;
    const Window w = RangeWindow(range, range == MonitorRange::OneMinute ? latestSample : latestClosed, now > 0 ? now : NowSeconds());
    if (w.live) {
        double sumDown = 0, sumUp = 0;
        int count = 0;
        for (const NetworkSample& s : netRecent_) {
            if (s.time < w.start || s.time > w.end)
                continue;
            sumDown += s.down;
            sumUp += s.up;
            out.downPeak = std::max(out.downPeak, double(s.down));
            out.upPeak = std::max(out.upPeak, double(s.up));
            ++count;
        }
        if (count > 0) {
            out.any = true;
            out.downAvg = sumDown / count;
            out.upAvg = sumUp / count;
        }
        return out;
    }
    double sumDown = 0, sumUp = 0;
    long long weight = 0;
    for (const NetworkBucket& b : netBuckets_) {
        if (b.start < w.start || b.start >= w.end || b.samples <= 0)
            continue;
        out.any = true;
        sumDown += double(b.downAvg) * b.samples;
        sumUp += double(b.upAvg) * b.samples;
        weight += b.samples;
        out.downPeak = std::max(out.downPeak, double(b.downPeak));
        out.upPeak = std::max(out.upPeak, double(b.upPeak));
    }
    if (weight > 0) {
        out.downAvg = sumDown / double(weight);
        out.upAvg = sumUp / double(weight);
    }
    return out;
}

SystemHistorySummary MonitorHistory::SystemSummary(MonitorRange range, long long now) const
{
    SystemHistorySummary out;
    if (!sysRecent_.empty()) {
        const SystemSample& last = sysRecent_.back();
        out.cpuNow = last.cpu;
        out.gpuNow = last.gpu >= 0 ? double(last.gpu) : -1.0;
        out.ramNow = last.ram;
    } else if (sysHasCurrent_ && sysCurrent_.samples > 0) {
        out.cpuNow = double(sysCurrent_.cpuSum) / sysCurrent_.samples;
        out.ramNow = double(sysCurrent_.ramSum) / sysCurrent_.samples;
        out.gpuNow = sysCurrent_.gpuSamples > 0 ? double(sysCurrent_.gpuSum) / sysCurrent_.gpuSamples : -1.0;
    } else if (!sysBuckets_.empty()) {
        const SystemBucket& last = sysBuckets_.back();
        out.cpuNow = last.cpuAvg;
        out.gpuNow = last.gpuAvg >= 0 ? double(last.gpuAvg) : -1.0;
        out.ramNow = last.ramAvg;
    }
    const long long latestSample = !sysRecent_.empty() ? sysRecent_.back().time : 0;
    const long long latestClosed = !sysBuckets_.empty() ? sysBuckets_.back().start + kBucketSeconds : 0;
    const Window w = RangeWindow(range, range == MonitorRange::OneMinute ? latestSample : latestClosed, now > 0 ? now : NowSeconds());
    if (w.live) {
        double cpuSum = 0, ramSum = 0, gpuSum = 0;
        int count = 0, gpuCount = 0;
        for (const SystemSample& s : sysRecent_) {
            if (s.time < w.start || s.time > w.end)
                continue;
            cpuSum += s.cpu;
            ramSum += s.ram;
            out.cpuPeak = std::max(out.cpuPeak, double(s.cpu));
            out.ramPeak = std::max(out.ramPeak, double(s.ram));
            ++count;
            if (s.gpu >= 0) {
                gpuSum += s.gpu;
                out.gpuPeak = std::max(out.gpuPeak, double(s.gpu));
                ++gpuCount;
            }
        }
        if (count > 0) {
            out.any = true;
            out.cpuAvg = cpuSum / count;
            out.ramAvg = ramSum / count;
        }
        if (gpuCount > 0) {
            out.gpuAny = true;
            out.gpuAvg = gpuSum / gpuCount;
        }
        return out;
    }
    double cpuSum = 0, ramSum = 0, gpuSum = 0;
    long long weight = 0, gpuWeight = 0;
    for (const SystemBucket& b : sysBuckets_) {
        if (b.start < w.start || b.start >= w.end || b.samples <= 0)
            continue;
        out.any = true;
        cpuSum += double(b.cpuAvg) * b.samples;
        ramSum += double(b.ramAvg) * b.samples;
        weight += b.samples;
        out.cpuPeak = std::max(out.cpuPeak, double(b.cpuPeak));
        out.ramPeak = std::max(out.ramPeak, double(b.ramPeak));
        if (b.gpuSamples > 0 && b.gpuAvg >= 0) {
            out.gpuAny = true;
            gpuSum += double(b.gpuAvg) * b.gpuSamples;
            gpuWeight += b.gpuSamples;
            out.gpuPeak = std::max(out.gpuPeak, double(b.gpuPeak >= 0 ? b.gpuPeak : b.gpuAvg));
        }
    }
    if (weight > 0) {
        out.cpuAvg = cpuSum / double(weight);
        out.ramAvg = ramSum / double(weight);
    }
    if (out.gpuAny && gpuWeight > 0)
        out.gpuAvg = gpuSum / double(gpuWeight);
    return out;
}

} // namespace atrium
