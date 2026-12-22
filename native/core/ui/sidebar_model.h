// Pure layout, date-grouping and relative-time logic for Sidebar (DESIGN.md §17).
#pragma once

#include "design_tokens.h"

#include <d2d1.h>

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace atrium::sidebar {

// Panel and section geometry (DIP, DESIGN.md §17).
inline constexpr float kWidth = 384.f;
inline constexpr float kPad = design::kSpaceL; // 16
inline constexpr float kContentWidth = kWidth - 2.f * kPad; // 352
inline constexpr float kEdgeMargin = design::kSpaceM; // 12
inline constexpr float kRadius = design::kRadiusXl; // 24
inline constexpr float kHeaderH = design::kRowXs; // 32
inline constexpr float kSplitterH = 9.f; // 1 Divider + 4 hit margin above and below
inline constexpr float kSplitterGripW = 32.f;
inline constexpr float kSplitterGripH = 4.f;
inline constexpr float kCardRadius = design::kRadiusS; // 8
inline constexpr float kCardPad = design::kSpaceM; // 12
inline constexpr float kCardGap = design::kSpaceS; // 8
inline constexpr float kImageRadius = design::kRadiusXs; // 4
inline constexpr float kImageMaxH = 160.f;
inline constexpr float kRecentRowH = design::kRowL; // 56
inline constexpr float kRecentGroupH = design::kRowXs; // 32
inline constexpr float kShelfTileW = 82.f;
inline constexpr float kShelfTileH = 96.f;
inline constexpr float kShelfTileGap = design::kSpaceS; // 8
inline constexpr size_t kShelfColumns = 4;               // 4 × 82 + 3 × 8 = 352
inline constexpr float kShelfIcon = 56.f;
inline constexpr float kShelfRemove = 20.f;
inline constexpr float kSearchH = design::kControlFieldHeight; // 40
inline constexpr float kSearchGap = design::kSpaceM;           // 12
inline constexpr float kActionGap = design::kSpaceXs;          // 4
inline constexpr float kConfirmNoteH = design::kTypeFootnoteLine + design::kSpaceXs; // the consequence under a confirming header
inline constexpr float kShelfMinBodyH = kShelfTileH + design::kSpaceS; // 104: one row of tiles + bottom air
inline constexpr float kMinBodyH = 64.f;
inline constexpr float kFadeH = 16.f;

enum class Section : uint8_t { Clipboard = 0, Recent = 1, Shelf = 2 };
inline constexpr size_t kSectionCount = 3;
inline constexpr std::array<float, kSectionCount> kDefaultWeights{5.f, 3.f, 2.f};

struct SectionConfig {
    std::array<bool, kSectionCount> enabled{true, true, true};
    std::array<bool, kSectionCount> collapsed{false, false, false};
    std::array<float, kSectionCount> weights = kDefaultWeights;
    std::array<float, kSectionCount> headerExtra{}; // a header taller than kHeaderH (the in-place confirmation's note)
};

struct SectionRects {
    bool visible = false;
    bool collapsed = false;
    D2D1_RECT_F header{};
    D2D1_RECT_F body{};
};

struct SplitterSlot {
    Section above = Section::Clipboard;
    Section below = Section::Recent;
    D2D1_RECT_F hitRect{};
    float lineY = 0;
    bool draggable = false;
};

struct Layout {
    std::array<SectionRects, kSectionCount> sections{};
    std::vector<SplitterSlot> splitters;
};

float MinBodyHeight(Section section);
Layout ComputeLayout(const SectionConfig& cfg, float left, float top, float width, float totalH);
std::array<float, kSectionCount> DragSplitter(const SectionConfig& cfg, const Layout& layout, size_t splitterIndex, float deltaY);

// Case-, width- and kana-insensitive substring match; an empty query matches everything.
bool MatchesQuery(std::wstring_view text, std::wstring_view query);
// The hover actions' buttons, right to left from `right`, centred on `midY` (slot 0 is the rightmost).
D2D1_RECT_F ActionRect(float right, float midY, size_t slot);
// Shelf's grid: the tile at `index`, and the height of `count` tiles.
D2D1_RECT_F ShelfTileRect(size_t index, float left, float top);
float ShelfContentHeight(size_t count);

enum class RecentGroup : uint8_t { Today = 0, Yesterday = 1, ThisWeek = 2, Earlier = 3 };

struct LocalDateTime {
    int year = 2000;
    int month = 1; // 1..12
    int day = 1;   // 1..31
    int hour = 0;  // 0..23
    int minute = 0; // 0..59
    int dayOfWeek = 0; // 0 = Sunday .. 6 = Saturday (matches SYSTEMTIME::wDayOfWeek)
};

LocalDateTime FileTimeToLocal(int64_t utcFileTime);
int64_t NowFileTime();
RecentGroup ClassifyRecentGroup(const LocalDateTime& item, const LocalDateTime& now);
const wchar_t* RecentGroupLabel(RecentGroup group);

// Relative time string per DESIGN.md §11: "<1h: Nm ago", "same day: 10:24", "yesterday: Yesterday 10:24", "earlier: Dec 3".
std::wstring FormatRelativeTime(int64_t itemFileTime, int64_t nowFileTime, const LocalDateTime& itemLocal, const LocalDateTime& nowLocal);

} // namespace atrium::sidebar
