// WeatherSource worker exit, WaitWeatherAsync, and notification tests. No network or real cache files are touched.
#include "shell/weather.h"
#include "ui/widget_faces.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

namespace {

constexpr UINT kWeatherMsg = WM_APP + 1;
std::atomic_bool g_notified{false};

LRESULT CALLBACK NotifyProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    return msg == kWeatherMsg ? (g_notified = true, 0) : DefWindowProcW(hwnd, msg, wp, lp);
}

void EnsureNotifyClassRegistered()
{
    static bool registered = false;
    if (!registered) {
        WNDCLASSW wc{.lpfnWndProc = NotifyProc, .lpszClassName = L"AtriumWeatherTestNotify"};
        RegisterClassW(&wc);
        registered = true;
    }
}

HWND CreateNotifyWindow()
{
    EnsureNotifyClassRegistered();
    g_notified = false;
    return CreateWindowExW(0, L"AtriumWeatherTestNotify", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
}

struct NotifyWindowGuard {
    HWND hwnd = nullptr;
    explicit NotifyWindowGuard(HWND w) : hwnd(w) {}
    NotifyWindowGuard(const NotifyWindowGuard&) = delete;
    NotifyWindowGuard& operator=(const NotifyWindowGuard&) = delete;
    ~NotifyWindowGuard()
    {
        if (hwnd)
            DestroyWindow(hwnd);
    }
};

std::shared_ptr<void> MakeEvent() { return std::shared_ptr<void>(CreateEventW(nullptr, TRUE, FALSE, nullptr), CloseHandle); }

struct FakeAsync {
    using AsyncStatus = winrt::Windows::Foundation::AsyncStatus;
    using Handler = std::function<void(const FakeAsync&, AsyncStatus)>;
    mutable std::mutex lock;
    mutable AsyncStatus status = AsyncStatus::Started;
    mutable Handler handler;
    mutable bool canceled = false;

    void Completed(Handler h) const
    {
        std::lock_guard g(lock);
        handler = std::move(h);
    }
    AsyncStatus Status() const
    {
        std::lock_guard g(lock);
        return status;
    }
    void Cancel() const
    {
        Handler h;
        {
            std::lock_guard g(lock);
            canceled = true;
            status = AsyncStatus::Canceled;
            h = handler;
        }
        if (h)
            h(*this, AsyncStatus::Canceled); // synchronous callback while caller must not hold wait lock
    }
    void Complete() const
    {
        Handler h;
        {
            std::lock_guard g(lock);
            status = AsyncStatus::Completed;
            h = handler;
        }
        if (h)
            h(*this, AsyncStatus::Completed);
    }
};

TEST(WeatherTest, TeardownCancelsBlockedFetcherWithoutPosting)
{
    using Clock = std::chrono::steady_clock;
    auto ms = [](Clock::time_point t0) { return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count(); };

    // 1. Teardown signals quit, joins the worker cleanly, and never posts even if the fetcher returns true.
    NotifyWindowGuard n1{CreateNotifyWindow()};
    ASSERT_NE(n1.hwnd, nullptr);
    auto entered = MakeEvent(), release = MakeEvent(), finished = MakeEvent();
    auto s1 = std::make_unique<atrium::WeatherSource>(n1.hwnd, kWeatherMsg, [entered, release, finished](const std::atomic_bool& quit, atrium::Weather& out) {
        SetEvent(entered.get());
        while (!quit && WaitForSingleObject(release.get(), 10) == WAIT_TIMEOUT) {}
        out = {.ok = true, .city = L"CancelledCity", .temp = 10.0f};
        SetEvent(finished.get());
        return true;
    });
    s1->SetActive(true);
    EXPECT_EQ(WaitForSingleObject(entered.get(), 3000), WAIT_OBJECT_0) << "worker entered blocked fetcher";
    const auto t0 = Clock::now();
    s1.reset();
    EXPECT_LT(ms(t0), 800) << "destructor joins cleanly once quit interrupts the fetcher";
    EXPECT_EQ(WaitForSingleObject(finished.get(), 0), WAIT_OBJECT_0) << "worker finished before destructor returned";
    for (auto dl = Clock::now() + std::chrono::milliseconds(30); Clock::now() < dl;) {
        for (MSG msg; PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE); DispatchMessageW(&msg)) {}
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 10, QS_ALLINPUT);
    }
    EXPECT_FALSE(g_notified) << "cancelled worker does not post to live notify window";
}

TEST(WeatherTest, CooperativeCancelJoinsBelowDetachThreshold)
{
    using Clock = std::chrono::steady_clock;
    auto ms = [](Clock::time_point t0) { return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count(); };

    // 2. Cooperative cancel joins well below the 250 ms detach threshold.
    std::atomic_bool step2{false};
    auto step1 = MakeEvent(), idle = MakeEvent();
    auto s2 = std::make_unique<atrium::WeatherSource>(nullptr, kWeatherMsg, [step1, idle, &step2](const std::atomic_bool& quit, atrium::Weather&) {
        SetEvent(step1.get());
        for (int i = 0; i < 500 && !quit; ++i)
            WaitForSingleObject(idle.get(), 10);
        if (!quit)
            step2 = true;
        return false;
    });
    s2->SetActive(true);
    EXPECT_EQ(WaitForSingleObject(step1.get(), 3000), WAIT_OBJECT_0) << "worker started step 1";
    const auto t0 = Clock::now();
    s2.reset();
    EXPECT_LT(ms(t0), 200) << "cooperative quit joins < 200 ms without running step 2";
    EXPECT_FALSE(step2) << "cooperative quit joins < 200 ms without running step 2";
}

TEST(WeatherTest, NormalFetchNotifiesAndUpdatesLatest)
{
    using Clock = std::chrono::steady_clock;

    // 3. Normal fetch notifies and updates Latest().
    NotifyWindowGuard n3{CreateNotifyWindow()};
    ASSERT_NE(n3.hwnd, nullptr);
    atrium::WeatherSource s3(n3.hwnd, kWeatherMsg, [](const std::atomic_bool&, atrium::Weather& out) {
        out = {.ok = true, .city = L"TestCity", .temp = 23.5f};
        return true;
    });
    s3.SetActive(true);
    for (auto dl = Clock::now() + std::chrono::seconds(3); !g_notified && Clock::now() < dl;) {
        for (MSG msg; PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE); DispatchMessageW(&msg)) {}
        if (!g_notified)
            MsgWaitForMultipleObjects(0, nullptr, FALSE, 20, QS_ALLINPUT);
    }
    EXPECT_TRUE(g_notified) << "notification and Latest() match";
    const atrium::Weather latest = s3.Latest();
    EXPECT_TRUE(latest.ok) << "notification and Latest() match";
    EXPECT_EQ(latest.city, L"TestCity") << "notification and Latest() match";
    EXPECT_EQ(latest.temp, 23.5f) << "notification and Latest() match";
}

TEST(WeatherTest, WaitWeatherAsyncCompletionTimeoutAndQuit)
{
    using Status = winrt::Windows::Foundation::AsyncStatus;

    // 4. WaitWeatherAsync: completion, timeout, and quit with synchronous Cancel()->Completed().
    struct FakeState {
        std::mutex lock;
        std::condition_variable wake;
        std::atomic_bool quit{false};
    };
    auto fs = std::make_shared<FakeState>();
    FakeAsync okOp;
    std::thread tOk([&] { okOp.Complete(); });
    EXPECT_TRUE(atrium::WaitWeatherAsync(okOp, fs, fs->lock, fs->wake, fs->quit, std::chrono::seconds(1))) << "WaitWeatherAsync returns true on completion";
    EXPECT_FALSE(okOp.canceled) << "WaitWeatherAsync returns true on completion";
    tOk.join();

    FakeAsync timeoutOp;
    bool timedOut = false;
    EXPECT_FALSE(atrium::WaitWeatherAsync(timeoutOp, fs, fs->lock, fs->wake, fs->quit, std::chrono::milliseconds(10), &timedOut))
        << "WaitWeatherAsync cancels and reports timeout";
    EXPECT_TRUE(timedOut) << "WaitWeatherAsync cancels and reports timeout";
    EXPECT_TRUE(timeoutOp.canceled) << "WaitWeatherAsync cancels and reports timeout";
    EXPECT_EQ(timeoutOp.Status(), Status::Canceled) << "WaitWeatherAsync cancels and reports timeout";

    FakeAsync quitOp;
    std::thread tQuit([&] {
        std::lock_guard g(fs->lock);
        fs->quit.store(true);
        fs->wake.notify_all();
    });
    EXPECT_FALSE(atrium::WaitWeatherAsync(quitOp, fs, fs->lock, fs->wake, fs->quit, std::chrono::seconds(1)))
        << "WaitWeatherAsync cancels and returns false on quit without deadlock";
    EXPECT_TRUE(quitOp.canceled) << "WaitWeatherAsync cancels and returns false on quit without deadlock";
    tQuit.join();
}

TEST(WeatherTest, ManualLocationCoordsGeocodingAndTimezone)
{
    double lat = 0, lon = 0;
    EXPECT_TRUE(atrium::ParseWeatherCoords(L"35.6762, 139.6503", lat, lon)) << "valid coords parse";
    EXPECT_NEAR(lat, 35.6762, 1e-4) << "latitude matches";
    EXPECT_NEAR(lon, 139.6503, 1e-4) << "longitude matches";
    EXPECT_FALSE(atrium::ParseWeatherCoords(L"95.0,10.0", lat, lon)) << "out-of-range latitude rejected";
    EXPECT_FALSE(atrium::ParseWeatherCoords(L"abc,10.0", lat, lon)) << "non-numeric coords rejected";

    std::wstring resolvedCity;
    const std::string geoBody = R"({"results":[{"name":"Kyoto","latitude":35.0116,"longitude":135.7681}]})";
    EXPECT_TRUE(atrium::ParseWeatherGeocodingJson(geoBody, lat, lon, resolvedCity)) << "Open-Meteo geocoding JSON parses";
    EXPECT_NEAR(lat, 35.0116, 1e-4) << "geocoded latitude matches";
    EXPECT_NEAR(lon, 135.7681, 1e-4) << "geocoded longitude matches";
    EXPECT_EQ(resolvedCity, L"Kyoto") << "geocoded name matches";

    const std::string multiGeo = R"({"results":[)"
                                 R"({"name":"Springfield","country":"United States","admin1":"Missouri","latitude":37.2153,"longitude":-93.2982},)"
                                 R"({"name":"Springfield","country":"United States","admin1":"Illinois","latitude":39.7817,"longitude":-89.6501}]})";
    EXPECT_TRUE(atrium::ParseWeatherGeocodingJson(multiGeo, lat, lon, resolvedCity, L"United States", L"Illinois"))
        << "Open-Meteo geocoding prefers matching country/region";
    EXPECT_NEAR(lat, 39.7817, 1e-4);
    EXPECT_NEAR(lon, -89.6501, 1e-4);

    const std::string forecastBody = R"({"utc_offset_seconds":32400,"current":{"time":"2026-12-04T09:00","temperature_2m":14.2,"weather_code":1,"is_day":1},)"
                                     R"("hourly":{"time":["2026-12-04T09:00"],"temperature_2m":[14.2],"weather_code":[1],"is_day":[1]},)"
                                     R"("daily":{"time":["2026-12-04"],"weather_code":[1],"temperature_2m_max":[16.0],"temperature_2m_min":[7.0]}})";
    atrium::Weather parsed;
    ASSERT_TRUE(atrium::ParseWeatherForecastJson(forecastBody, 35.6762, 139.6503, L"Tokyo", true, parsed)) << "forecast JSON parses utc_offset_seconds";
    EXPECT_TRUE(parsed.hasUtcOffset && parsed.utcOffsetSeconds == 32400) << "utc_offset_seconds preserved";
    parsed.cacheManual = true;
    parsed.cacheCountry = L"Japan";
    parsed.cacheRegion = L"Tokyo";
    parsed.cacheCity = L"Tokyo";
    parsed.cacheCoords = L"35.6762,139.6503";
    parsed.cacheLang = L"en";

    atrium::Weather roundTrip;
    ASSERT_TRUE(atrium::WeatherFromJsonString(atrium::WeatherToJsonString(parsed), roundTrip)) << "weather cache round trips utcOffsetSeconds";
    EXPECT_TRUE(roundTrip.hasUtcOffset && roundTrip.utcOffsetSeconds == 32400) << "utcOffsetSeconds survives cache serialization";
    atrium::WeatherLocationOverride tokyoOv{true, L"Japan", L"Tokyo", L"Tokyo", 35.6762, 139.6503};
    EXPECT_TRUE(atrium::WeatherCacheMatches(roundTrip, tokyoOv, true));
    EXPECT_FALSE(atrium::WeatherCacheMatches(roundTrip, tokyoOv, false)) << "language mismatch invalidates weather cache";
    EXPECT_FALSE(atrium::WeatherCacheMatches(roundTrip, atrium::WeatherLocationOverride{}, true)) << "manual-vs-auto mismatch invalidates weather cache";

    SYSTEMTIME tzNow{};
    EXPECT_TRUE(atrium::ResolveWidgetTimeZone(L"Tokyo Standard Time", tzNow)) << "known Windows timezone key resolves";
    EXPECT_FALSE(atrium::ResolveWidgetTimeZone(L"NonExistent_Zone", tzNow)) << "unknown timezone key returns false";

    const SYSTEMTIME utcSample{2026, 12, 5, 4, 0, 30, 0, 0};
    const SYSTEMTIME shifted = atrium::ApplyUtcOffsetSeconds(utcSample, 9 * 3600 + 1800); // +09:30
    EXPECT_TRUE(shifted.wDay == 4 && shifted.wHour == 10 && shifted.wMinute == 0) << "UTC offset shifts calendar hour and minute cleanly";
}

} // namespace

TEST(WeatherTest, ReuseOnlyNearbyAutomaticCity)
{
    atrium::Weather w;
    w.placed = true;
    w.lat = 28.23;
    w.lon = 112.93;
    w.city = L"长沙";
    w.cacheLang = L"zh";
    EXPECT_EQ(atrium::CachedWeatherCity(w, 28.24, 112.94, false), w.city);
    EXPECT_TRUE(atrium::CachedWeatherCity(w, 39.9, 116.4, false).empty());
    EXPECT_TRUE(atrium::CachedWeatherCity(w, 28.24, 112.94, true).empty());
    w.cacheManual = true;
    EXPECT_TRUE(atrium::CachedWeatherCity(w, 28.24, 112.94, false).empty());
}
