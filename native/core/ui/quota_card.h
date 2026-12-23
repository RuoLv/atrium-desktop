// The quota card, opened by clicking the menu bar's quota entry: a compact piece of the bar's glass
// with the account's remaining Credits, today's and the last seven days' token usage split into
// cached / sent / received, a 7-day by 24-hour token heatmap and the most recent calls.
#pragma once

#include "design_tokens.h"
#include "shell/quota_monitor.h"
#include "ui/kit.h"
#include "ui/surface.h"

#include <windows.h>

#include <cstdint>
#include <string>
#include <thread>

namespace atrium {

class QuotaCard {
public:
    explicit QuotaCard(HINSTANCE instance);
    ~QuotaCard();
    QuotaCard(const QuotaCard&) = delete;
    QuotaCard& operator=(const QuotaCard&) = delete;

    // anchor: the quota entry on the menu bar (screen px); bar: the bar's glass; account: the menu
    // bar's latest reading of /api/user/self.
    void Open(RECT anchor, RECT bar, const QuotaReading& account);
    void Close();
    bool Visible() const { return surface_.Visible(); }
    ULONGLONG LastClosed() const { return lastClosed_; }
    void SetRadius(float dip)
    {
        radius_ = dip;
        surface_.SetRadius(dip);
    }
    // The endpoint the usage is read from (settings: quotaUrl, quotaToken, quotaUser).
    void SetConfig(const std::wstring& url, const std::wstring& token, const std::wstring& user);
    void SetQuota(const QuotaReading& reading);

private:
    static constexpr UINT kMsgUsage = WM_APP + 0x71;
    static constexpr UINT_PTR kRefreshTimer = 1;
    static constexpr uint64_t kFinalBit = 1ULL << 63;
    void EnsureUsage();
    void StartSync(bool fetchRecent);
    void StopSync();
    void Place();
    void Paint(Canvas& c);
    float Height() const;
    D2D1_SIZE_F Size() const { return D2D1::SizeF(design::kPopupWidth, Height()); }
    std::wstring AccountLine() const;
    std::wstring RequestsLine() const;
    std::wstring HeatStatusText() const;
    bool TodayReady() const;
    bool WeekReady() const;
    bool Loading() const;
    bool Failed() const;
    bool Message(UINT m, WPARAM w, LPARAM l, LRESULT& result);

    Surface surface_;
    RECT anchor_{}, bar_{};
    float radius_ = 24;
    ULONGLONG lastClosed_ = 0;
    QuotaReading account_;
    QuotaUsage usage_;
    bool haveUsage_ = false;
    bool loadedUsage_ = false;
    bool syncing_ = false;
    uint64_t syncSeq_ = 0;
    ULONGLONG usageAt_ = 0;
    ULONGLONG recentAt_ = 0;
    std::wstring url_, token_, user_;
    std::wstring updated_;
    std::thread worker_;
    HANDLE quit_ = nullptr;
};

} // namespace atrium
