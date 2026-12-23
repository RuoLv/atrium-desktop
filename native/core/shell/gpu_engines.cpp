#include "shell/gpu_engines.h"

#include <pdhmsg.h>

#include <algorithm>

namespace atrium {

// An instance: "pid_1234_luid_0x00000000_0x00012345_phys_0_eng_0_engtype_3D".
std::wstring GpuEngines::Key(std::wstring_view instance)
{
    const size_t luidPos = instance.find(L"luid_");
    const size_t engPos = instance.find(L"engtype_");
    if (luidPos == std::wstring_view::npos || engPos == std::wstring_view::npos)
        return {};
    const size_t physPos = instance.find(L"_phys_", luidPos);
    std::wstring key(physPos != std::wstring_view::npos ? instance.substr(luidPos, physPos - luidPos) : instance.substr(luidPos));
    key.push_back(L'|');
    key.append(instance.substr(engPos));
    return key;
}

void GpuEngines::Open()
{
    if (query_)
        return;
    if (PdhOpenQueryW(nullptr, 0, &query_) != ERROR_SUCCESS) {
        query_ = nullptr;
        return;
    }
    if (PdhAddEnglishCounterW(query_, L"\\GPU Engine(*)\\Utilization Percentage", 0, &counter_) != ERROR_SUCCESS) {
        Close();
        return;
    }
    collected_ = PdhCollectQueryData(query_) == ERROR_SUCCESS;
}

void GpuEngines::Close()
{
    if (query_)
        PdhCloseQuery(query_);
    query_ = nullptr;
    counter_ = nullptr;
    collected_ = false;
}

GpuEngines::Result GpuEngines::Read(const Visitor& each)
{
    std::unique_lock guard(lock_);
    count_ = 0;
    if (!query_)
        return Result::Unavailable;
    if (PdhCollectQueryData(query_) != ERROR_SUCCESS) {
        Close();
        return Result::Unavailable;
    }
    if (!collected_) {
        collected_ = true;
        return Result::First;
    }
    DWORD bytes = 0, count = 0;
    PDH_STATUS st = PdhGetFormattedCounterArrayW(counter_, PDH_FMT_DOUBLE, &bytes, &count, nullptr);
    if (st == static_cast<PDH_STATUS>(PDH_MORE_DATA) && bytes > 0) {
        if (buffer_.size() < bytes)
            buffer_.resize(bytes);
        st = PdhGetFormattedCounterArrayW(counter_, PDH_FMT_DOUBLE, &bytes, &count, reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buffer_.data()));
    }
    if (st != ERROR_SUCCESS || count == 0)
        return Result::Unavailable;
    count_ = count;
    guard.unlock();
    VisitLast(each);
    return Result::Read;
}

void GpuEngines::VisitLast(const Visitor& each) const
{
    std::lock_guard guard(lock_);
    const auto* items = reinterpret_cast<const PDH_FMT_COUNTERVALUE_ITEM_W*>(buffer_.data());
    for (DWORD i = 0; i < count_; ++i)
        if (items[i].szName) {
            const PDH_FMT_COUNTERVALUE& v = items[i].FmtValue;
            const bool valid = v.CStatus == PDH_CSTATUS_VALID_DATA || v.CStatus == PDH_CSTATUS_NEW_DATA;
            each(items[i].szName, valid ? std::max(0.0, v.doubleValue) : 0.0);
        }
}

} // namespace atrium
