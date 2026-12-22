// Pure layout, date-grouping and relative-time logic for Sidebar.
#include "ui/sidebar_model.h"

#include "localization.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>

namespace atrium::sidebar {

namespace {

// Civil date to days since 1970-01-01 (Howard Hinnant's algorithm).
int64_t DaysSinceEpoch(int year, int month, int day)
{
    const auto y = static_cast<int64_t>(year) - (month <= 2 ? 1 : 0);
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const auto yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153u * static_cast<unsigned>(month + (month > 2 ? -3 : 9)) + 2u) / 5u + static_cast<unsigned>(day) - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

const wchar_t* ShortMonthLabel(int month)
{
    switch (month) {
    case 1: return Tr(L"Jan");
    case 2: return Tr(L"Feb");
    case 3: return Tr(L"Mar");
    case 4: return Tr(L"Apr");
    case 5: return Tr(L"May", L"shortmonth");
    case 6: return Tr(L"Jun");
    case 7: return Tr(L"Jul");
    case 8: return Tr(L"Aug");
    case 9: return Tr(L"Sep");
    case 10: return Tr(L"Oct");
    case 11: return Tr(L"Nov");
    case 12: return Tr(L"Dec");
    default: return L"";
    }
}

void DistributeBodies(const SectionConfig& cfg, const std::vector<size_t>& expanded, float bodyAvail, std::array<float, kSectionCount>& heights)
{
    if (expanded.empty() || bodyAvail <= 0.f)
        return;
    if (expanded.size() == 1) {
        heights[expanded[0]] = bodyAvail;
        return;
    }

    std::array<float, kSectionCount> mins{};
    float minSum = 0.f;
    for (size_t idx : expanded) {
        mins[idx] = MinBodyHeight(static_cast<Section>(idx));
        minSum += mins[idx];
    }
    if (minSum >= bodyAvail) {
        const float scale = minSum > 0.f ? bodyAvail / minSum : 0.f;
        for (size_t idx : expanded)
            heights[idx] = mins[idx] * scale;
        return;
    }

    std::array<bool, kSectionCount> locked{};
    float remaining = bodyAvail;
    for (size_t pass = 0; pass < expanded.size(); ++pass) {
        float weightSum = 0.f;
        for (size_t idx : expanded)
            if (!locked[idx])
                weightSum += std::max(0.05f, cfg.weights[idx]);
        if (weightSum <= 0.f)
            break;
        bool clampedAny = false;
        for (size_t idx : expanded) {
            if (locked[idx])
                continue;
            const float share = remaining * (std::max(0.05f, cfg.weights[idx]) / weightSum);
            if (share < mins[idx]) {
                heights[idx] = mins[idx];
                locked[idx] = true;
                remaining = std::max(0.f, remaining - mins[idx]);
                clampedAny = true;
            }
        }
        if (!clampedAny) {
            for (size_t idx : expanded)
                if (!locked[idx])
                    heights[idx] = remaining * (std::max(0.05f, cfg.weights[idx]) / weightSum);
            break;
        }
    }
}

} // namespace

float MinBodyHeight(Section section) { return section == Section::Shelf ? kShelfMinBodyH : kMinBodyH; }

Layout ComputeLayout(const SectionConfig& cfg, float left, float top, float width, float totalH)
{
    Layout out;
    std::vector<size_t> visible;
    std::vector<size_t> expanded;
    visible.reserve(kSectionCount);
    expanded.reserve(kSectionCount);
    for (size_t i = 0; i < kSectionCount; ++i) {
        if (!cfg.enabled[i])
            continue;
        visible.push_back(i);
        if (!cfg.collapsed[i])
            expanded.push_back(i);
    }
    if (visible.empty())
        return out;

    const float splitterTotal = visible.size() > 1 ? static_cast<float>(visible.size() - 1) * kSplitterH : 0.f;
    float headerTotal = static_cast<float>(visible.size()) * kHeaderH;
    for (const size_t idx : visible)
        headerTotal += cfg.headerExtra[idx];
    const float bodyAvail = std::max(0.f, totalH - splitterTotal - headerTotal);

    std::array<float, kSectionCount> bodyH{};
    DistributeBodies(cfg, expanded, bodyAvail, bodyH);

    float y = top;
    const float right = left + width;
    for (size_t vi = 0; vi < visible.size(); ++vi) {
        const size_t idx = visible[vi];
        SectionRects& sr = out.sections[idx];
        sr.visible = true;
        sr.collapsed = cfg.collapsed[idx];
        sr.header = D2D1::RectF(left, y, right, y + kHeaderH + cfg.headerExtra[idx]);
        y = sr.header.bottom;
        if (!sr.collapsed && bodyH[idx] > 0.f) {
            sr.body = D2D1::RectF(left, y, right, y + bodyH[idx]);
            y += bodyH[idx];
        } else {
            sr.body = D2D1::RectF(left, y, right, y);
        }
        if (vi + 1 < visible.size()) {
            const size_t nextIdx = visible[vi + 1];
            SplitterSlot slot;
            slot.above = static_cast<Section>(idx);
            slot.below = static_cast<Section>(nextIdx);
            slot.hitRect = D2D1::RectF(left, y, right, y + kSplitterH);
            slot.lineY = y + kSplitterH * 0.5f;
            slot.draggable = !cfg.collapsed[idx] && !cfg.collapsed[nextIdx];
            out.splitters.push_back(slot);
            y += kSplitterH;
        }
    }
    return out;
}

std::array<float, kSectionCount> DragSplitter(const SectionConfig& cfg, const Layout& layout, size_t splitterIndex, float deltaY)
{
    std::array<float, kSectionCount> next = cfg.weights;
    if (splitterIndex >= layout.splitters.size())
        return next;
    const SplitterSlot& sp = layout.splitters[splitterIndex];
    if (!sp.draggable)
        return next;

    const size_t a = static_cast<size_t>(sp.above);
    const size_t b = static_cast<size_t>(sp.below);
    const float curA = std::max(0.f, layout.sections[a].body.bottom - layout.sections[a].body.top);
    const float curB = std::max(0.f, layout.sections[b].body.bottom - layout.sections[b].body.top);
    const float pairTotal = curA + curB;
    if (pairTotal <= 1.f)
        return next;

    float minA = MinBodyHeight(sp.above);
    float minB = MinBodyHeight(sp.below);
    if (minA + minB > pairTotal) {
        const float scale = pairTotal / (minA + minB);
        minA *= scale;
        minB *= scale;
    }

    const float newA = std::clamp(curA + deltaY, minA, pairTotal - minB);
    const float newB = pairTotal - newA;

    // Derive weights from actual current expanded heights so dragging starts smoothly with no dead zone
    // and leaves the third section's height unchanged.
    std::array<float, kSectionCount> heights{};
    float sumH = 0.f;
    for (size_t i = 0; i < kSectionCount; ++i) {
        if (!layout.sections[i].visible || layout.sections[i].collapsed)
            continue;
        heights[i] = i == a ? newA : i == b ? newB : std::max(0.f, layout.sections[i].body.bottom - layout.sections[i].body.top);
        sumH += heights[i];
    }
    if (sumH <= 1.f)
        return next;

    for (size_t i = 0; i < kSectionCount; ++i)
        if (layout.sections[i].visible && !layout.sections[i].collapsed)
            next[i] = std::max(0.1f, heights[i] / sumH * 10.f);
    return next;
}

LocalDateTime FileTimeToLocal(int64_t utcFileTime)
{
    const uint64_t raw = static_cast<uint64_t>(std::max<int64_t>(0, utcFileTime));
    FILETIME ft{static_cast<DWORD>(raw & 0xFFFFFFFFULL), static_cast<DWORD>(raw >> 32)};
    SYSTEMTIME utc{}, local{};
    if (!FileTimeToSystemTime(&ft, &utc) || !SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local))
        return {};
    return {local.wYear, local.wMonth, local.wDay, local.wHour, local.wMinute, local.wDayOfWeek};
}

int64_t NowFileTime()
{
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    return static_cast<int64_t>((static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime);
}

RecentGroup ClassifyRecentGroup(const LocalDateTime& item, const LocalDateTime& now)
{
    const int64_t dayDiff = DaysSinceEpoch(now.year, now.month, now.day) - DaysSinceEpoch(item.year, item.month, item.day);
    if (dayDiff <= 0)
        return RecentGroup::Today;
    if (dayDiff == 1)
        return RecentGroup::Yesterday;
    // Week starts on Monday (SYSTEMTIME::wDayOfWeek: Sun=0, Mon=1 .. Sat=6).
    const int64_t daysSinceMonday = (now.dayOfWeek + 6) % 7;
    if (dayDiff <= daysSinceMonday)
        return RecentGroup::ThisWeek;
    return RecentGroup::Earlier;
}

const wchar_t* RecentGroupLabel(RecentGroup group)
{
    switch (group) {
    case RecentGroup::Today: return Tr(L"Today");
    case RecentGroup::Yesterday: return Tr(L"Yesterday");
    case RecentGroup::ThisWeek: return Tr(L"This week");
    case RecentGroup::Earlier: return Tr(L"Earlier");
    }
    return L"";
}

std::wstring FormatRelativeTime(int64_t itemFileTime, int64_t nowFileTime, const LocalDateTime& itemLocal, const LocalDateTime& nowLocal)
{
    constexpr int64_t kTicksPerSec = 10'000'000LL;
    const int64_t diffSec = (nowFileTime - itemFileTime) / kTicksPerSec;
    if (diffSec >= 0 && diffSec < 3600) {
        const int mins = std::max(1, static_cast<int>(diffSec / 60));
        return TrFormat(L"%dm ago", mins);
    }

    const int64_t dayDiff = DaysSinceEpoch(nowLocal.year, nowLocal.month, nowLocal.day) - DaysSinceEpoch(itemLocal.year, itemLocal.month, itemLocal.day);
    wchar_t hhmm[16] = {};
    swprintf_s(hhmm, L"%02d:%02d", itemLocal.hour, itemLocal.minute);
    if (dayDiff <= 0)
        return hhmm;
    if (dayDiff == 1)
        return TrFormat(L"Yesterday %s", hhmm);
    return TrFormat(L"%s %d", ShortMonthLabel(itemLocal.month), itemLocal.day);
}

bool MatchesQuery(std::wstring_view text, std::wstring_view query)
{
    return query.empty() ||
           FindNLSStringEx(LOCALE_NAME_USER_DEFAULT, FIND_FROMSTART | LINGUISTIC_IGNORECASE | NORM_IGNOREWIDTH | NORM_IGNOREKANATYPE, text.data(),
                           static_cast<int>(text.size()), query.data(), static_cast<int>(query.size()), nullptr, nullptr, nullptr, 0) >= 0;
}

D2D1_RECT_F ActionRect(float right, float midY, size_t slot)
{
    const float d = design::kControlIconButtonSmall;
    const float r = right - static_cast<float>(slot) * (d + kActionGap);
    return D2D1::RectF(r - d, midY - d * 0.5f, r, midY + d * 0.5f);
}

D2D1_RECT_F ShelfTileRect(size_t index, float left, float top)
{
    const size_t row = index / kShelfColumns, column = index % kShelfColumns;
    const float x = left + static_cast<float>(column) * (kShelfTileW + kShelfTileGap);
    const float y = top + static_cast<float>(row) * (kShelfTileH + kShelfTileGap);
    return D2D1::RectF(x, y, x + kShelfTileW, y + kShelfTileH);
}

float ShelfContentHeight(size_t count)
{
    if (count == 0)
        return 0.f;
    const size_t rows = (count + kShelfColumns - 1) / kShelfColumns;
    return static_cast<float>(rows) * kShelfTileH + static_cast<float>(rows - 1) * kShelfTileGap;
}

} // namespace atrium::sidebar
