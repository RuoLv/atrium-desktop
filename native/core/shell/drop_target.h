// Reusable OLE IDropTarget wrapper for an HWND accepting files via CF_HDROP or Shell IDLists (LINK/COPY only).
#pragma once

#include <windows.h>
#include <oleidl.h>
#include <winrt/base.h>

#include <functional>
#include <string>
#include <vector>

namespace atrium::drop_target {

struct Callbacks {
    std::function<bool(POINT screenPt)> onEnter;
    std::function<bool(POINT screenPt)> onOver;
    std::function<void()> onLeave;
    std::function<bool(POINT screenPt, const std::vector<std::wstring>& paths)> onDrop;
};

// Pure / testable helpers.
DWORD AllowedDropEffect(DWORD offeredEffects);
bool HasFileDropData(IDataObject* data);
std::vector<std::wstring> ExtractPathsFromDataObject(IDataObject* data);

// Registers an IDropTarget on `hwnd` (requires OLE STA on the thread) and revokes it on destruction.
class DropTarget {
public:
    DropTarget(HWND hwnd, Callbacks callbacks);
    ~DropTarget();
    DropTarget(const DropTarget&) = delete;
    DropTarget& operator=(const DropTarget&) = delete;

    bool Registered() const { return registered_; }

private:
    HWND hwnd_ = nullptr;
    winrt::com_ptr<IDropTarget> target_;
    bool registered_ = false;
};

} // namespace atrium::drop_target
