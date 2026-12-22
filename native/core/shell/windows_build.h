// Windows shell behaviour changes at feature releases, independently of the application's manifest.
#pragma once

#include <windows.h>

namespace atrium {

inline DWORD WindowsBuild()
{
    static const DWORD kBuild = [] {
        OSVERSIONINFOW v{sizeof(v)};
        auto get = reinterpret_cast<LONG(WINAPI*)(OSVERSIONINFOW*)>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"));
        return get && get(&v) == 0 ? v.dwBuildNumber : 0UL;
    }();
    return kBuild;
}

} // namespace atrium
