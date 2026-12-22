// Two-layer layout computation for Spotlight.
#include "ui/spotlight_layout.h"

#include <algorithm>

namespace atrium::spotlight {

ContentLayout MeasureContent(std::span<const Row> rows, bool hasResults, float maxListH, float filterH)
{
    ContentLayout out;
    out.filterH = filterH;
    out.footer = hasResults;
    out.rowTops.reserve(rows.size());
    float y = 0.f;
    for (const Row& r : rows) {
        out.rowTops.push_back(y);
        y += r.header ? kHeaderH : kRowH;
    }
    out.contentH = y;
    const float topH = kFieldH + filterH;
    if (rows.empty()) {
        out.targetH = topH;
        return out;
    }
    const float footerH = hasResults ? kFooterH : 0.f;
    out.targetH = topH + 2.f * kListPad + std::min(out.contentH, maxListH) + footerH;
    out.viewH = std::min(maxListH, std::max(0.f, out.targetH - topH - 2.f * kListPad - footerH));
    out.maxScroll = std::max(0.f, out.contentH - out.viewH);
    return out;
}

FrameLayout Frame(const ContentLayout& content, float w, float shownH)
{
    const float top = kFieldH + content.filterH;
    const float footerH = content.footer ? kFooterH : 0.f;
    FrameLayout f;
    f.listTop = top + kListPad;
    f.listBottom = std::max(f.listTop, shownH - footerH - kListPad);
    f.footerTop = content.footer ? std::max(top, shownH - kFooterH) : shownH;
    f.plateRight = content.maxScroll > 1.f ? (w - 16.f) : (w - kRowInset);
    return f;
}

} // namespace atrium::spotlight
