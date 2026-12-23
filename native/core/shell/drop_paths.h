// The files of a drag (CF_HDROP), for the bar's drop targets.
#pragma once

#include <windows.h>

#include <objidl.h>
#include <shellapi.h>

#include <string>
#include <vector>

namespace atrium {

inline constexpr wchar_t kStacksKey[] = L"#stacks";

// At most `maxCount` paths, those longer than `maxLength` left out.
inline std::vector<std::wstring> DropPaths(IDataObject* data, size_t maxCount = 64, size_t maxLength = 32767)
{
    std::vector<std::wstring> paths;
    FORMATETC fe{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM sm{};
    if (!data || FAILED(data->GetData(&fe, &sm)))
        return paths;
    if (auto* drop = static_cast<HDROP>(GlobalLock(sm.hGlobal))) {
        const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
        for (UINT i = 0; i < count && paths.size() < maxCount; ++i) {
            const UINT len = DragQueryFileW(drop, i, nullptr, 0);
            if (len == 0 || len > maxLength)
                continue;
            std::wstring path(len + 1, L'\0');
            path.resize(DragQueryFileW(drop, i, path.data(), len + 1));
            paths.push_back(std::move(path));
        }
        GlobalUnlock(sm.hGlobal);
    }
    ReleaseStgMedium(&sm);
    return paths;
}

inline bool IsFolderPath(const std::wstring& path)
{
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
}

} // namespace atrium
