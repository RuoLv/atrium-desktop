#include "shell/app_usage.h"

#include "shell/gpu_engines.h"
#include "shell/icon_pack.h"
#include "shell/program_info.h"
#include "win32_path.h"

#include <dxgi1_4.h>
#include <winternl.h>

#include <winrt/base.h>

#include <algorithm>
#include <chrono>
#include <map>
#include <set>
#include <unordered_map>

namespace atrium {

namespace {

constexpr std::chrono::milliseconds kWarmup{400}, kEvery{2000};

struct ProcessRow {
    DWORD parent = 0;
    uint64_t created = 0, cpu = 0, memory = 0;
    std::wstring image;
};

// The start of SYSTEM_PROCESS_INFORMATION; winternl.h leaves these fields unnamed.
struct ProcessTimes {
    ULONG next, threads;
    LARGE_INTEGER privateWorkingSet;
    ULONG hardFaults, threadsHigh;
    ULONGLONG cycles;
    LARGE_INTEGER created, user, kernel;
};

std::unordered_map<DWORD, ProcessRow> Processes(std::vector<BYTE>& buffer)
{
    static const auto kQuery =
        reinterpret_cast<decltype(&NtQuerySystemInformation)>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation"));
    std::unordered_map<DWORD, ProcessRow> out;
    ULONG needed = 0;
    NTSTATUS st;
    while ((st = kQuery(SystemProcessInformation, buffer.data(), ULONG(buffer.size()), &needed)) == NTSTATUS(0xC0000004L)) // STATUS_INFO_LENGTH_MISMATCH
        buffer.resize(size_t(needed) + 64 * 1024);
    if (st < 0)
        return out;
    for (const BYTE* at = buffer.data();;) {
        const auto& p = *reinterpret_cast<const SYSTEM_PROCESS_INFORMATION*>(at);
        const auto& times = *reinterpret_cast<const ProcessTimes*>(at);
        if (const auto pid = DWORD(reinterpret_cast<ULONG_PTR>(p.UniqueProcessId)))
            out[pid] = {DWORD(reinterpret_cast<ULONG_PTR>(p.Reserved2)), uint64_t(times.created.QuadPart),
                        uint64_t(times.user.QuadPart + times.kernel.QuadPart), uint64_t(times.privateWorkingSet.QuadPart),
                        p.ImageName.Buffer ? std::wstring(p.ImageName.Buffer, p.ImageName.Length / sizeof(wchar_t)) : std::wstring()};
        if (!p.NextEntryOffset)
            break;
        at += p.NextEntryOffset;
    }
    return out;
}

// A web view runs beside the app that shows it: its process is the app's.
DWORD HostOf(const std::unordered_map<DWORD, ProcessRow>& all, DWORD pid)
{
    for (;;) {
        const ProcessRow& p = all.at(pid);
        const auto parent = all.find(p.parent);
        if (_wcsicmp(p.image.c_str(), L"msedgewebview2.exe") != 0 || parent == all.end() || parent->second.created > p.created)
            return pid;
        pid = p.parent;
    }
}

std::wstring AdapterName(const std::wstring& engine)
{
    LUID luid{};
    unsigned high = 0, low = 0;
    winrt::com_ptr<IDXGIFactory4> factory;
    winrt::com_ptr<IDXGIAdapter1> adapter;
    DXGI_ADAPTER_DESC1 desc{};
    if (swscanf_s(engine.c_str(), L"luid_0x%x_0x%x", &high, &low) != 2 || FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.put()))))
        return {};
    luid.HighPart = LONG(high);
    luid.LowPart = low;
    return SUCCEEDED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(adapter.put()))) && SUCCEEDED(adapter->GetDesc1(&desc)) ? desc.Description : L"";
}

class Sampler {
public:
    explicit Sampler(std::weak_ptr<const GpuEngines> engines) : gpu_(std::move(engines)) {}

    AppUsageReading Read(int iconPx, const std::shared_ptr<IconPack>& pack)
    {
        const auto now = std::chrono::steady_clock::now();
        const auto processes = Processes(buffer_);
        const double span =
            double(std::chrono::duration_cast<std::chrono::nanoseconds>(now - last_).count()) / 100.0 * GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
        std::map<std::wstring, AppUsage> apps;
        std::unordered_map<DWORD, std::wstring> keyOf;
        for (const auto& [pid, p] : processes) {
            const std::wstring& key = keyOf[pid] = KeyOf(processes, HostOf(processes, pid));
            AppUsage& app = apps[key];
            app.key = key;
            app.pids.push_back(pid);
            app.memory += p.memory;
            if (const auto old = cpu_.find({pid, p.created}); old != cpu_.end())
                app.cpu += double(p.cpu - old->second) / span * 100;
        }
        cpu_.clear();
        for (const auto& [pid, p] : processes)
            cpu_[{pid, p.created}] = p.cpu;
        last_ = now;

        AppUsageReading out{.read = true};
        std::map<std::pair<std::wstring, std::wstring>, double> byApp; // app, engine
        std::map<std::wstring, double> engines;
        if (auto gpu = gpu_.lock())
            gpu->VisitLast([&](std::wstring_view instance, double percent) {
                const std::wstring engine = GpuEngines::Key(instance);
                const auto pid =
                    keyOf.find(DWORD(wcstoul(std::wstring(instance.substr(std::min<size_t>(4, instance.size()))).c_str(), nullptr, 10))); // "pid_N_"
                if (engine.empty() || pid == keyOf.end())
                    return;
                engines[engine] += percent;
                byApp[{pid->second, engine}] += percent;
            });
        for (const auto& [id, percent] : byApp)
            apps[id.first].gpu = std::max(apps[id.first].gpu, std::min(percent, 100.0));
        if (!engines.empty()) {
            const std::wstring busiest = std::ranges::max_element(engines, {}, [](const auto& e) { return e.second; })->first;
            const std::wstring luid = busiest.substr(0, busiest.find(L'|'));
            if (!adapters_.contains(luid))
                adapters_[luid] = AdapterName(luid);
            out.graphics = adapters_[luid];
        }

        std::vector<AppUsage*> order;
        order.reserve(apps.size());
        for (auto& [_, app] : apps)
            order.push_back(&app);
        std::set<AppUsage*> shown;
        auto top = [&](auto value) {
            std::ranges::sort(order, std::greater{}, value);
            shown.insert(order.begin(), order.begin() + ptrdiff_t(std::min(order.size(), AppUsageReader::kTop)));
        };
        top([](const AppUsage* a) { return a->cpu; });
        top([](const AppUsage* a) { return a->gpu; });
        top([](const AppUsage* a) { return double(a->memory); });
        for (AppUsage* app : shown) {
            const bool file = app->key.find(L'\\') != std::wstring::npos;
            auto [seen, fresh] = known_.try_emplace(app->key);
            if (fresh) {
                seen->second.first = file ? ProgramName(app->key) : app->key;
                if (file)
                    seen->second.second = ProgramIcon(app->key, app->key, seen->second.first, iconPx, pack);
            }
            app->name = seen->second.first;
            app->icon = seen->second.second;
            out.apps.push_back(std::move(*app));
        }
        return out;
    }

private:
    std::wstring KeyOf(const std::unordered_map<DWORD, ProcessRow>& all, DWORD pid)
    {
        const ProcessRow& p = all.at(pid);
        std::wstring& path = paths_[{pid, p.created}];
        if (path.empty()) {
            path = FoldCase(BestEffortProcessImagePath(pid));
            if (path.empty())
                path = p.image;
        }
        return path;
    }

    std::weak_ptr<const GpuEngines> gpu_;
    std::vector<BYTE> buffer_ = std::vector<BYTE>(512 * 1024);
    std::chrono::steady_clock::time_point last_ = std::chrono::steady_clock::now();
    std::map<std::pair<DWORD, uint64_t>, uint64_t> cpu_;      // by process and its start
    std::map<std::pair<DWORD, uint64_t>, std::wstring> paths_;
    std::map<std::wstring, std::wstring> adapters_;
    std::map<std::wstring, std::pair<std::wstring, IconImage>> known_; // name and icon by key
};

} // namespace

AppUsageReader::AppUsageReader(HWND notify, UINT message) : notify_(notify), message_(message) {}

AppUsageReader::~AppUsageReader()
{
    {
        std::lock_guard g(lock_);
        quit_ = true;
    }
    wake_.notify_all();
    if (thread_.joinable())
        thread_.join();
}

void AppUsageReader::Start(int iconPx, std::shared_ptr<IconPack> pack, std::weak_ptr<const GpuEngines> engines)
{
    {
        std::lock_guard g(lock_);
        active_ = true;
        iconPx_ = iconPx;
        pack_ = std::move(pack);
        engines_ = std::move(engines);
        latest_ = {};
    }
    if (!thread_.joinable())
        thread_ = std::thread([this] { Run(); });
    wake_.notify_all();
}

void AppUsageReader::Stop()
{
    {
        std::lock_guard g(lock_);
        active_ = false;
    }
    wake_.notify_all();
}

AppUsageReading AppUsageReader::Latest()
{
    std::lock_guard g(lock_);
    return latest_;
}

void AppUsageReader::Run()
{
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    std::unique_lock g(lock_);
    while (!quit_) {
        wake_.wait(g, [this] { return quit_ || active_; });
        if (quit_)
            break;
        const int px = iconPx_;
        const auto pack = pack_;
        Sampler sampler(engines_); // one opening's
        for (auto wait = kWarmup; active_ && !quit_; wait = kEvery) {
            g.unlock();
            AppUsageReading reading = sampler.Read(px, pack);
            g.lock();
            if (wait == kEvery && active_) { // the first one only starts the rates
                latest_ = std::move(reading);
                PostMessageW(notify_, message_, 0, 0);
            }
            wake_.wait_for(g, wait, [this] { return quit_ || !active_; });
        }
    }
    g.unlock();
    winrt::uninit_apartment();
}

std::wstring ProcessorName()
{
    wchar_t name[128]{};
    DWORD bytes = sizeof(name);
    RegGetValueW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"ProcessorNameString", RRF_RT_REG_SZ, nullptr, name, &bytes);
    std::wstring s = name;
    s.erase(s.find_last_not_of(L' ') + 1);
    return s;
}

} // namespace atrium
