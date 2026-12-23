// The menu bar's history card, opened by clicking the network speed or CPU/GPU/RAM entries: a compact
// piece of the bar's glass with the current values, averages and peaks for 10 minutes, 1 hour, 6 hours
// or 24 hours, and the history graph of that window.
#pragma once

#include "design_tokens.h"
#include "shell/monitor_history.h"
#include "ui/surface.h"

#include <windows.h>

namespace atrium {

class MonitorCard {
public:
    enum class Mode { Network, System };

    MonitorCard(HINSTANCE instance, const MonitorHistory* history);
    ~MonitorCard();
    MonitorCard(const MonitorCard&) = delete;
    MonitorCard& operator=(const MonitorCard&) = delete;

    // anchor: the clicked entry on the menu bar (screen px); bar: the bar's glass.
    void Open(Mode mode, RECT anchor, RECT bar);
    void Close();
    bool Visible() const { return surface_.Visible(); }
    ULONGLONG LastClosed() const { return lastClosed_; }
    Mode CurrentMode() const { return mode_; }
    void SetRadius(float dip)
    {
        radius_ = dip;
        surface_.SetRadius(dip);
    }
    // A new sample of `mode` arrived: repaint while that card is on screen.
    void OnSample(Mode mode);

private:
    D2D1_RECT_F TabRect(int index) const;
    int TabAt(float x, float y) const;
    void Place();
    void Paint(Canvas& c);
    void PaintHeader(Canvas& c, const Theme& t);
    void PaintEmpty(Canvas& c, const Theme& t);
    void PaintNetwork(Canvas& c, const Theme& t);
    void PaintSystem(Canvas& c, const Theme& t);
    float Height() const;
    D2D1_SIZE_F Size() const;
    bool Message(UINT m, WPARAM w, LPARAM l, LRESULT& result);

    Surface surface_;
    const MonitorHistory* history_ = nullptr;
    Mode mode_ = Mode::Network;
    MonitorRange range_ = MonitorRange::OneMinute;
    RECT anchor_{}, bar_{};
    float radius_ = 24;
    float placedHeight_ = 0;
    ULONGLONG lastClosed_ = 0;
    int hoverTab_ = -1;
    int pressedTab_ = -1;
    bool tracking_ = false;
};

} // namespace atrium
