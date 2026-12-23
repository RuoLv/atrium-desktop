#include "shell/system_monitor.h"

#include "shell/gpu_engines.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <string>
#include <string_view>
#include <unordered_map>

namespace atrium {

namespace {

uint64_t FileTimeU64(FILETIME f) { return (uint64_t(f.dwHighDateTime) << 32) | f.dwLowDateTime; }

} // namespace

struct SystemMonitor::Impl {
    std::shared_ptr<GpuEngines> gpu = std::make_shared<GpuEngines>();

    // As Task Manager: the busiest engine of any adapter.
    int SampleGpu()
    {
        std::unordered_map<std::wstring, double> engines;
        const GpuEngines::Result read = gpu->Read([&](std::wstring_view instance, double percent) {
            if (const std::wstring key = GpuEngines::Key(instance); !key.empty())
                engines[key] += percent;
        });
        if (read == GpuEngines::Result::First)
            return 0;
        if (read == GpuEngines::Result::Unavailable || engines.empty())
            return -1;
        double peak = 0;
        for (const auto& [_, percent] : engines)
            peak = std::max(peak, percent);
        return std::clamp(int(std::lround(peak)), 0, 100);
    }
};

SystemMonitor::SystemMonitor() : impl_(std::make_unique<Impl>()) {}

SystemMonitor::~SystemMonitor() = default;

std::shared_ptr<const GpuEngines> SystemMonitor::Engines() const { return impl_->gpu; }

void SystemMonitor::Prime()
{
    FILETIME idle{}, kernel{}, user{};
    if (GetSystemTimes(&idle, &kernel, &user)) {
        cpuIdle_ = FileTimeU64(idle);
        cpuTotal_ = FileTimeU64(kernel) + FileTimeU64(user);
    }
    if (impl_)
        impl_->gpu->Open();
}

SystemUsage SystemMonitor::Sample()
{
    SystemUsage out;
    FILETIME idle{}, kernel{}, user{};
    if (GetSystemTimes(&idle, &kernel, &user)) {
        const uint64_t i = FileTimeU64(idle), total = FileTimeU64(kernel) + FileTimeU64(user);
        if (cpuTotal_ && total > cpuTotal_) {
            const double busy = 1.0 - double(i - cpuIdle_) / double(total - cpuTotal_);
            lastCpu_ = std::clamp(int(std::lround(busy * 100.0)), 0, 100);
        }
        cpuIdle_ = i;
        cpuTotal_ = total;
    }
    out.cpuPercent = lastCpu_;

    if (MEMORYSTATUSEX ms{sizeof(ms)}; GlobalMemoryStatusEx(&ms))
        out.ramPercent = std::clamp(int(ms.dwMemoryLoad), 0, 100);

    if (impl_)
        out.gpuPercent = impl_->SampleGpu();
    return out;
}

} // namespace atrium
