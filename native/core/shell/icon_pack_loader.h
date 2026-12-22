// Loads an icon pack off the UI thread and posts the result to the host window.
#pragma once

#include "shell/icon_pack.h"

#include <windows.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace atrium {

class IconPackLoader {
public:
    struct Result {
        uint64_t sequence = 0;
        std::wstring id;
        std::shared_ptr<IconPack> pack;
        std::wstring error;
    };

    IconPackLoader(HWND ui, UINT readyMsg);
    ~IconPackLoader();
    IconPackLoader(const IconPackLoader&) = delete;
    IconPackLoader& operator=(const IconPackLoader&) = delete;

    // Starts loading `id` from `root`. A request that has not started replaces an earlier pending
    // one; `sequence` identifies the newest one. The caller keeps its current pack until the ready
    // message arrives, then asks for the result and ignores stale sequences.
    uint64_t Request(const std::wstring& root, const std::wstring& id);
    // The newest finished load, if any. UI thread only.
    std::optional<Result> TakeResult();

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace atrium
