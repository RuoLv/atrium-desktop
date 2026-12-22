// One millisecond clock for animations shared by the UI thread and the render
// thread (QueryPerformanceCounter, monotonic).
#pragma once

#include <windows.h>

#include <string>

namespace atrium {

inline double ClockMs()
{
    static const LARGE_INTEGER kFreq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return double(now.QuadPart) * 1000.0 / double(kFreq.QuadPart);
}

// Delay until just past the next whole second, shared by clocks that show seconds.
inline UINT NextSecondDelayMs(unsigned milliseconds) { return 1000u - milliseconds + 16u; }

// Use the user's time pattern on both the bar and calendar. If the long format
// also omits seconds, insert them after the minutes when requested.
inline std::wstring FormatClockTime(const SYSTEMTIME& now, bool seconds)
{
    wchar_t t[64]{};
    GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, seconds ? 0 : TIME_NOSECONDS, &now, nullptr, t, 64);
    if (seconds) {
        wchar_t plain[64] = {};
        GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, &now, nullptr, plain, 64);
        if (std::wstring(t) == plain) {
            wchar_t pattern[64] = {};
            if (GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, LOCALE_STIMEFORMAT, pattern, ARRAYSIZE(pattern)) > 0) {
                std::wstring withSeconds = pattern;
                const size_t minute = withSeconds.rfind(L'm');
                if (minute != std::wstring::npos) {
                    withSeconds.insert(minute + 1, L":ss");
                    GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &now, withSeconds.c_str(), t, ARRAYSIZE(t));
                }
            }
        }
    }
    return t;
}

} // namespace atrium
