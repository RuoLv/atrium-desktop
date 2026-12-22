// Two-layer layout for Spotlight: ContentLayout measures rows against the panel's target height
// whenever results change (used for scrolling selection into view), while FrameLayout derives per-frame
// bounds from the animated shownH (used for clipping, scrollbar thumb and pointer hit-testing).
#pragma once

#include "design_tokens.h"
#include "ui/spotlight_results.h"

#include <span>
#include <vector>

namespace atrium::spotlight {

// Panel and list geometry (DIP).
inline constexpr float kW = 768.f;
inline constexpr float kFieldH = design::kControlFieldHeightLarge;
inline constexpr float kFilterChipH = design::kControlButtonHeightSmall;
inline constexpr float kFilterH = kFilterChipH + design::kSpaceS;
inline constexpr float kRowH = design::kRowS;
inline constexpr float kHeaderH = 24.f;
inline constexpr float kListPad = design::kSpaceS;
inline constexpr float kMaxList = 600.f;
inline constexpr float kFooterH = 28.f;
inline constexpr float kRowInset = design::kSpaceS;
inline constexpr float kScrollTrackPad = 4.f;
inline constexpr float kScrollMinThumb = 28.f;

struct ContentLayout {
    std::vector<float> rowTops; // each row's offset from list top
    float filterH = 0;          // height of the file-source filter row below the field (0 when hidden)
    float contentH = 0;         // sum of all row heights
    float targetH = kFieldH;    // glass target height
    float viewH = 0;            // visible list height at targetH
    float maxScroll = 0;
    bool footer = false; // true when at least one Result exists
};

struct FrameLayout {
    float listTop = 0, listBottom = 0; // listBottom follows animated shownH
    float footerTop = 0;               // shownH when no footer
    float plateRight = 0;
};

ContentLayout MeasureContent(std::span<const Row> rows, bool hasResults, float maxListH, float filterH = 0.f);
FrameLayout Frame(const ContentLayout& content, float w, float shownH);

} // namespace atrium::spotlight
