// The GPU engines' load, a reading per process and engine (PDH, what Task Manager shows).
#pragma once

#include <windows.h>
#include <pdh.h>

#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace atrium {

class GpuEngines {
public:
    enum class Result { Unavailable, First, Read }; // First: a rate needs a second reading
    GpuEngines() = default;
    ~GpuEngines() { Close(); }
    GpuEngines(const GpuEngines&) = delete;
    GpuEngines& operator=(const GpuEngines&) = delete;

    void Open();
    void Close();
    using Visitor = std::function<void(std::wstring_view instance, double percent)>;
    Result Read(const Visitor& each);
    // The system card reads the last complete batch from the menu bar, without another PDH query.
    void VisitLast(const Visitor& each) const;

    // Adapter and engine type of an instance ("luid_0x.._0x..|engtype_3D"): Task Manager adds the
    // processes up per such key and shows the busiest one. Empty when it is neither.
    static std::wstring Key(std::wstring_view instance);

private:
    PDH_HQUERY query_ = nullptr;
    PDH_HCOUNTER counter_ = nullptr;
    mutable std::mutex lock_;
    DWORD count_ = 0;
    std::vector<BYTE> buffer_;
    bool collected_ = false;
};

} // namespace atrium
