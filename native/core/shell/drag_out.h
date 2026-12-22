// System OLE drag-out helpers (SHDoDragDrop, COPY | LINK only) for files, text and images.
#pragma once

#include <windows.h>
#include <objidl.h>
#include <winrt/base.h>

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace atrium::drag_out {

inline constexpr DWORD kAllowedEffects = DROPEFFECT_COPY | DROPEFFECT_LINK;
inline constexpr int64_t kOneDayFileTimeTicks = 24LL * 3600LL * 10'000'000LL;

struct DragResult {
    HRESULT hr = E_FAIL;
    DWORD effect = DROPEFFECT_NONE;
    bool dropped = false;
};

// Starts a modal system drag from Atrium's OLE-initialized STA UI thread.
// Allowed effects are strictly DROPEFFECT_COPY | DROPEFFECT_LINK (never MOVE).
DragResult DragFiles(HWND owner, std::span<const std::wstring> paths);
DragResult DragText(HWND owner, std::wstring_view text);
DragResult DragImage(HWND owner, std::span<const uint8_t> pngBytes);

// Building blocks exposed for unit testing without starting a modal mouse drag.
winrt::com_ptr<IDataObject> CreateFilesDataObject(std::span<const std::wstring> paths);
winrt::com_ptr<IDataObject> CreateTextDataObject(std::wstring_view text);
winrt::com_ptr<IDataObject> CreateImageDataObject(std::span<const uint8_t> pngBytes, const std::wstring& tempDirOverride = {});

std::vector<uint8_t> BuildDibV5FromPng(std::span<const uint8_t> pngBytes, int* widthOut = nullptr, int* heightOut = nullptr);
std::wstring DefaultTempDragDir();
size_t PruneTempDragFiles(const std::wstring& dir, int64_t nowFileTime, int64_t maxAgeTicks = kOneDayFileTimeTicks);
std::wstring WriteTempDragPng(std::span<const uint8_t> pngBytes, const std::wstring& dirOverride = {}, int64_t nowFileTime = 0);

} // namespace atrium::drag_out
