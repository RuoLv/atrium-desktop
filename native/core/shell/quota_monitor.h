// The menu bar's optional API quota entry: one HTTP GET to a configured endpoint (a New API style
// `/api/user/self`), with a Bearer token and a `new-api-user` header, read every five seconds while
// the owning menu bar shows `quota`. The reading is the response's `data.quota / 10000` Credits.
#pragma once

#include <windows.h>

#include <string>
#include <string_view>

namespace atrium {

constexpr double kQuotaCreditsPerUnit = 10000.0;
constexpr DWORD kQuotaPollMs = 5000;

struct QuotaReading {
    bool ok = false;
    double credits = 0; // remaining quota in Credits (data.quota / 10000)
    bool operator==(const QuotaReading&) const = default;
};

// The `data.quota` of a `{"success":true,"data":{"quota":…}}` response in Credits; false for anything else.
bool ParseQuotaResponse(std::string_view body, double& credits);

// GETs `url` with `Authorization: Bearer <token>` and `new-api-user: <user>` (each omitted when empty);
// the body on HTTP 200, empty on any failure. Returns without waiting when `quit` is set.
std::string FetchQuotaBody(const std::wstring& url, const std::wstring& token, const std::wstring& user, HANDLE quit);

} // namespace atrium
