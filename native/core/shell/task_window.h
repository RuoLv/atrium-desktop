// Resolve the visible bounds and capture source of a taskbar window.
#pragma once

#include <windows.h>

namespace atrium {

// Some desktop apps (e.g. Foxmail) minimize a zero-sized application window.
// Keep that HWND for task identity and commands, but measure and capture its
// visible form. A form with its own taskbar button is already a separate task.
inline HWND TaskWindowBounds(HWND task, RECT& bounds)
{
    if (!GetWindowRect(task, &bounds))
        return nullptr;
    if (!IsRectEmpty(&bounds) || !(GetWindowLongPtrW(task, GWL_STYLE) & WS_MINIMIZEBOX))
        return task;
    const HWND form = GetLastActivePopup(task);
    if (!form || form == task || !IsWindowVisible(form) || IsIconic(form) || GetAncestor(form, GA_ROOTOWNER) != task ||
        (GetWindowLongPtrW(form, GWL_EXSTYLE) & (WS_EX_APPWINDOW | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)))
        return task;
    DWORD taskPid = 0, formPid = 0;
    GetWindowThreadProcessId(task, &taskPid);
    GetWindowThreadProcessId(form, &formPid);
    if (!taskPid || taskPid != formPid || !GetWindowRect(form, &bounds))
        return nullptr;
    return form;
}

} // namespace atrium
