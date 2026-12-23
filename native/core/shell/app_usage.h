// What each app takes of the processor, the graphics and the memory, for the menu bar's system card:
// its processes added up, a web view's counted for the app that hosts it. Read on a worker thread
// every two seconds, only while the card is open.
#pragma once

#include "icon_image.h"

#include <windows.h>

#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace atrium {

class IconPack;
class GpuEngines;

struct AppUsage {
    std::wstring key;  // the program's path folded, or its image name
    std::wstring name;
    double cpu = 0, gpu = 0; // percent of the whole machine's
    uint64_t memory = 0;     // private working set, as Task Manager's
    IconImage icon;
    std::vector<DWORD> pids; // members of this app, matched to the task snapshot on the UI thread
};

struct AppUsageReading {
    std::vector<AppUsage> apps; // those among the most of any of the three
    std::wstring graphics;      // the busiest adapter's name
    bool read = false;
};

class AppUsageReader {
public:
    static constexpr size_t kTop = 5;
    // `message` is posted to `notify` with each reading.
    AppUsageReader(HWND notify, UINT message);
    ~AppUsageReader();
    AppUsageReader(const AppUsageReader&) = delete;
    AppUsageReader& operator=(const AppUsageReader&) = delete;

    void Start(int iconPx, std::shared_ptr<IconPack> pack, std::weak_ptr<const GpuEngines> engines);
    void Stop();
    AppUsageReading Latest();

private:
    void Run();

    HWND notify_;
    UINT message_;
    std::mutex lock_;
    std::condition_variable wake_;
    bool active_ = false, quit_ = false;
    int iconPx_ = 0;
    std::shared_ptr<IconPack> pack_;
    std::weak_ptr<const GpuEngines> engines_;
    AppUsageReading latest_;
    std::thread thread_;
};

std::wstring ProcessorName(); // "AMD Ryzen 7 7840H"

} // namespace atrium
