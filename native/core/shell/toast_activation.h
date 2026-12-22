// Original Windows toast actions. Only the identity crosses the UI/worker boundary.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace atrium {

struct ToastClick {
    uint64_t cardId;
    uint32_t externalId;
    int64_t created;
    std::wstring appId;
};

bool SupportsToastActivation(std::wstring_view appId);
std::wstring ReadWpnToastXml(const std::wstring& dbPath, const ToastClick& click);
std::wstring ToastLaunchArgument(std::wstring_view appId, std::wstring_view xml);
bool ActivateToast(const std::wstring& dbPath, const ToastClick& click);

} // namespace atrium
