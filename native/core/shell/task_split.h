// barCombine off (#503): every window of an app gets its own icon on the bar. The app's first
// window keeps the app's item and key; each other window follows it under a key of its own,
// the app's key and the window's handle.
#pragma once

#include "task_model.h"

#include <windows.h>

#include <algorithm>
#include <cwchar>
#include <functional>
#include <string>
#include <vector>

namespace atrium {

inline constexpr wchar_t kWindowKeySep = L'\x1F';

inline std::wstring WindowItemKey(const std::wstring& app, HWND window)
{
    wchar_t hex[20];
    swprintf_s(hex, L"%llx", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(window)));
    return app + kWindowKeySep + hex;
}

// The app a bar key belongs to: itself, or the app of a window's own icon.
inline std::wstring AppKeyOf(const std::wstring& key) { return key.substr(0, key.find(kWindowKeySep)); }

// The window of a window's own icon; nullptr for an app's key.
inline HWND WindowOfKey(const std::wstring& key)
{
    const size_t at = key.find(kWindowKeySep);
    return at == std::wstring::npos ? nullptr : reinterpret_cast<HWND>(static_cast<uintptr_t>(wcstoull(key.c_str() + at + 1, nullptr, 16)));
}

// `order`: when a window was first seen (smaller first), so the icons keep their places as windows
// take turns in front. `title`: a window's title, the name of its icon. The badge and the attention
// of the app as a whole (a tray icon flashing) stay on its first icon.
inline std::vector<TaskItem> SplitTaskWindows(const std::vector<TaskItem>& items, const std::function<uint64_t(HWND)>& order,
                                              const std::function<std::wstring(HWND)>& title)
{
    std::vector<TaskItem> out;
    out.reserve(items.size());
    for (const TaskItem& item : items) {
        if (item.windows.size() < 2) {
            out.push_back(item);
            continue;
        }
        std::vector<HWND> windows = item.windows;
        std::ranges::stable_sort(windows, {}, order);
        for (size_t i = 0; i < windows.size(); ++i) {
            const HWND w = windows[i];
            TaskItem t = item;
            const bool flashing = std::ranges::find(item.flashing, w) != item.flashing.end();
            t.windows = {w};
            t.flashing = flashing ? std::vector<HWND>{w} : std::vector<HWND>{};
            t.active = item.active && w == item.windows.front();
            t.attention = flashing || (i == 0 && item.attention && item.flashing.empty());
            if (std::wstring name = title(w); !name.empty())
                t.name = std::move(name);
            if (i > 0) {
                t.key = WindowItemKey(item.key, w);
                t.badge = 0;
            }
            out.push_back(std::move(t));
        }
    }
    return out;
}

} // namespace atrium
