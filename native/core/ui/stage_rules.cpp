// Win32 queries for Stage Manager window classification, arranged state, and held mouse buttons.
#include "ui/stage_rules.h"

#include "win32_path.h"

#include <iterator>

namespace atrium {

namespace {

using IsWindowArrangedFn = BOOL(WINAPI*)(HWND);

IsWindowArrangedFn ResolveIsWindowArranged()
{
    static const auto kFn = []() -> IsWindowArrangedFn {
        HMODULE user32 = GetModuleHandleW(L"user32.dll");
        return user32 ? reinterpret_cast<IsWindowArrangedFn>(GetProcAddress(user32, "IsWindowArranged")) : nullptr;
    }();
    return kFn;
}

std::wstring ReadWindowClassName(HWND window)
{
    wchar_t buf[128]{};
    const int len = window ? GetClassNameW(window, buf, static_cast<int>(std::size(buf))) : 0;
    return len > 0 ? std::wstring(buf, static_cast<size_t>(len)) : std::wstring{};
}

} // namespace

bool IsStageWindowArranged(HWND window)
{
    if (!window || !IsWindow(window) || IsIconic(window) || IsZoomed(window))
        return false;
    const auto fn = ResolveIsWindowArranged();
    return fn != nullptr && fn(window) != FALSE;
}

bool IsStageSystemOverlayWindow(HWND window)
{
    if (!window)
        return false;
    const std::wstring cls = ReadWindowClassName(window);
    if (cls.empty())
        return false;
    // Fast path: most overlay rules match by class alone; only query the image path when a rule needs it.
    bool needsProcess = false;
    for (const StageOverlayRule& rule : StageSystemOverlayRules()) {
        if (cls != rule.className)
            continue;
        if (rule.processName.empty())
            return true;
        needsProcess = true;
    }
    if (!needsProcess)
        return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    if (!pid)
        return false;
    return IsStageSystemOverlay(cls, BestEffortProcessImagePath(pid));
}

bool QueryStageMouseButtonsHeld()
{
    const bool swapped = GetSystemMetrics(SM_SWAPBUTTON) != 0;
    const int primary = swapped ? VK_RBUTTON : VK_LBUTTON;
    const int secondary = swapped ? VK_LBUTTON : VK_RBUTTON;
    return ((GetAsyncKeyState(primary) | GetAsyncKeyState(secondary)) & 0x8000) != 0;
}

StageWindowProbe ProbeStageWindow(HWND window)
{
    StageWindowProbe probe;
    probe.hwnd = window;
    if (!window)
        return probe;
    probe.className = ReadWindowClassName(window);
    GetWindowThreadProcessId(window, &probe.pid);
    probe.ownProcess = probe.pid != 0 && probe.pid == GetCurrentProcessId();
    if (probe.pid != 0)
        probe.processName = std::wstring(ProcessImageBasename(BestEffortProcessImagePath(probe.pid)));
    probe.arranged = IsStageWindowArranged(window);
    probe.systemOverlay = IsStageSystemOverlay(probe.className, probe.processName);
    return probe;
}

} // namespace atrium
