// The system's VPN connections (shell/vpn.h): the default phonebook's entries with the connections
// up now marked (RasEnumEntries, RasEnumConnections), RAS connect/disconnect notices
// (RasConnectionNotification), a dial with the entry's saved credentials (RasDial on a callback,
// password wiped with SecureZeroMemory as soon as the dial starts, waited out against the stop
// event and 45 seconds), hand-off to rasphone.exe when credentials are needed, and hang-up.
#include "shell/vpn.h"

#include "log.h"
#include "shell/shell_launch.h"

#include <ras.h>
#include <raserror.h> // ERROR_BUFFER_TOO_SMALL, ERROR_NO_CONNECTION: RAS's own codes, not winerror.h's

#include <algorithm>
#include <mutex>

namespace atrium {

namespace {

constexpr DWORD kDialMs = 45000; // a dial's longest wait

// The phonebook's entries (the default one, where Windows' own VPN settings writes what it adds).
std::vector<RASENTRYNAMEW> Entries()
{
    std::vector<RASENTRYNAMEW> out;
    DWORD bytes = 0, count = 0;
    DWORD err = RasEnumEntriesW(nullptr, nullptr, nullptr, &bytes, &count);
    if (err != ERROR_BUFFER_TOO_SMALL || bytes < sizeof(RASENTRYNAMEW))
        return out;
    out.assign(bytes / sizeof(RASENTRYNAMEW) + 1, {});
    for (RASENTRYNAMEW& e : out)
        e.dwSize = sizeof(RASENTRYNAMEW);
    bytes = DWORD(out.size() * sizeof(RASENTRYNAMEW));
    if (RasEnumEntriesW(nullptr, nullptr, out.data(), &bytes, &count) != 0)
        out.clear();
    else
        out.resize(std::min<size_t>(count, out.size()));
    return out;
}

// The connections up now, whoever dialed them.
std::vector<RASCONNW> ActiveConnections()
{
    std::vector<RASCONNW> out;
    DWORD bytes = 0, count = 0;
    DWORD err = RasEnumConnectionsW(nullptr, &bytes, &count);
    if (err != ERROR_BUFFER_TOO_SMALL || bytes < sizeof(RASCONNW))
        return out;
    out.assign(bytes / sizeof(RASCONNW) + 1, {});
    for (RASCONNW& c : out)
        c.dwSize = sizeof(RASCONNW);
    bytes = DWORD(out.size() * sizeof(RASCONNW));
    if (RasEnumConnectionsW(out.data(), &bytes, &count) != 0)
        out.clear();
    else
        out.resize(std::min<size_t>(count, out.size()));
    return out;
}

// True when the entry is configured to authenticate without a saved RAS password (Windows logon
// credentials, EAP/certificate, or non-RAS credentials).
bool EntryUsesNonPasswordAuth(const std::wstring& name)
{
    DWORD bytes = 0;
    const DWORD probe = RasGetEntryPropertiesW(nullptr, name.c_str(), nullptr, &bytes, nullptr, nullptr);
    if ((probe != ERROR_BUFFER_TOO_SMALL && probe != 0) || bytes < sizeof(RASENTRYW))
        return false;
    std::vector<BYTE> buf(bytes);
    auto* entry = reinterpret_cast<RASENTRYW*>(buf.data());
    entry->dwSize = sizeof(RASENTRYW);
    if (RasGetEntryPropertiesW(nullptr, name.c_str(), entry, &bytes, nullptr, nullptr) != 0)
        return false;
    return (entry->dwfOptions & (RASEO_UseLogonCredentials | RASEO_RequireEAP)) != 0 || (entry->dwfOptions2 & RASEO2_DontUseRasCredentials) != 0;
}

// The one dial under way (the control centre dials on its own worker, one at a time): the callback
// comes from RAS's own thread, so it finishes under the lock and wakes the waiter; once the waiter
// has looked, the record is disarmed and a late notification does nothing.
struct DialRecord {
    std::mutex lock;
    HANDLE done = nullptr;
    bool armed = false, finished = false, up = false;
    DWORD error = 0;
};
DialRecord g_dial;

void CALLBACK DialNotify(UINT, RASCONNSTATE state, DWORD dwError)
{
    std::lock_guard lk(g_dial.lock);
    if (!g_dial.armed || g_dial.finished)
        return;
    if (dwError == 0 && state != RASCS_Connected && state != RASCS_Disconnected)
        return; // on its way
    g_dial.finished = true;
    g_dial.up = dwError == 0 && state == RASCS_Connected;
    g_dial.error = dwError;
    SetEvent(g_dial.done);
}

std::wstring RasphonePath()
{
    wchar_t sysDir[MAX_PATH] = {};
    const UINT n = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (n > 0 && n < MAX_PATH)
        return std::wstring(sysDir, n) + L"\\rasphone.exe";
    return L"rasphone.exe";
}

} // namespace

VpnFailure ClassifyVpnError(DWORD rasError, bool timedOut)
{
    switch (rasError) {
    case ERROR_INTERACTIVE_MODE:
    case ERROR_ACTION_REQUIRED: return VpnFailure::NoCredentials;
    case ERROR_AUTHENTICATION_FAILURE:
    case ERROR_PASSWD_EXPIRED:
    case ERROR_CHANGING_PASSWORD:
    case ERROR_EAPTLS_CACHE_CREDENTIALS_INVALID:
    case ERROR_EAPTLS_SCARD_CACHE_CREDENTIALS_INVALID:
    case ERROR_EAPTLS_PASSWD_INVALID: return VpnFailure::Auth;
    case ERROR_NO_RESPONSES:
    case ERROR_NO_ANSWER:
    case ERROR_NO_CARRIER:
    case ERROR_PPP_TIMEOUT:
    case ERROR_PPP_NO_RESPONSE:
    case ERROR_BAD_ADDRESS_SPECIFIED:
    case ERROR_OAKLEY_TIMED_OUT:
    case ERROR_AUTOMATIC_VPN_FAILED:
    case ERROR_VPN_GRE_BLOCKED:
    case ERROR_VPN_REFUSED:
    case ERROR_VPN_TIMEOUT:
    case ERROR_DNSNAME_NOT_RESOLVABLE: return VpnFailure::ServerUnreachable;
    default: return timedOut ? VpnFailure::ServerUnreachable : VpnFailure::Other;
    }
}

bool VpnFailureNeedsDialer(VpnFailure failure) { return failure == VpnFailure::NoCredentials || failure == VpnFailure::Auth; }

std::wstring FormatRasphoneDialArgs(std::wstring_view entryName)
{
    if (entryName.empty() || entryName.size() > RAS_MaxEntryName)
        return {};
    for (wchar_t ch : entryName)
        if (ch == L'\0' || ch == L'\r' || ch == L'\n')
            return {};
    // Standard Windows command-line quoting for `-d "<entry>"`.
    std::wstring out = L"-d \"";
    size_t slashes = 0;
    for (wchar_t ch : entryName) {
        if (ch == L'\\') {
            ++slashes;
        } else if (ch == L'"') {
            out.append(slashes * 2 + 1, L'\\');
            out.push_back(L'"');
            slashes = 0;
        } else {
            out.append(slashes, L'\\');
            out.push_back(ch);
            slashes = 0;
        }
    }
    out.append(slashes * 2, L'\\');
    out.push_back(L'"');
    return out;
}

std::vector<VpnEntry> ListVpns()
{
    std::vector<VpnEntry> out;
    for (const RASENTRYNAMEW& e : Entries())
        out.push_back({e.szEntryName, false});
    for (const RASCONNW& c : ActiveConnections()) {
        const auto it = std::ranges::find_if(out, [&](const VpnEntry& v) { return _wcsicmp(v.name.c_str(), c.szEntryName) == 0; });
        if (it != out.end())
            it->connected = true;
        else if (c.szEntryName[0]) // up but not in the phonebook: still a connection to show
            out.push_back({c.szEntryName, true});
    }
    return out;
}

bool WatchVpnChanges(HANDLE event)
{
    if (!event)
        return false;
    const DWORD err = RasConnectionNotificationW(static_cast<HRASCONN>(INVALID_HANDLE_VALUE), event, RASCN_Connection | RASCN_Disconnection);
    if (err != 0)
        Log(L"vpn: RasConnectionNotification failed (%lu)", err);
    return err == 0;
}

VpnWake WaitForVpnWake(HANDLE wake, HANDLE rasEvent)
{
    HANDLE handles[2] = {wake, rasEvent};
    const DWORD count = rasEvent ? 2 : 1;
    const DWORD which = WaitForMultipleObjects(count, handles, FALSE, INFINITE);
    if (which == WAIT_OBJECT_0)
        return VpnWake::Task;
    if (rasEvent && which == WAIT_OBJECT_0 + 1)
        return VpnWake::Changed;
    return VpnWake::Error;
}

VpnDialResult DialVpn(const std::wstring& name, HANDLE stop)
{
    if (name.empty() || name.size() > RAS_MaxEntryName)
        return {VpnDial::Failed, VpnFailure::Other, 0};

    RASDIALPARAMSW params{};
    params.dwSize = sizeof(params);
    wcsncpy_s(params.szEntryName, name.c_str(), _TRUNCATE);
    auto wipePassword = [&] { SecureZeroMemory(params.szPassword, sizeof(params.szPassword)); };

    // The entry's stored user name and password (RasGetEntryDialParams); never logged.
    BOOL hasPassword = FALSE;
    const DWORD got = RasGetEntryDialParamsW(nullptr, &params, &hasPassword);
    const bool savedPassword = got == 0 && (hasPassword != FALSE || params.szPassword[0] != L'\0');
    Log(L"vpn: dial of %s reads stored credentials (result %lu, user %d, password %d)", name.c_str(), got, int(params.szUserName[0] != L'\0'),
        int(savedPassword));
    if (got == ERROR_CANNOT_FIND_PHONEBOOK_ENTRY) {
        wipePassword();
        return {VpnDial::Failed, VpnFailure::Other, got};
    }
    if (!savedPassword && !EntryUsesNonPasswordAuth(name)) {
        wipePassword();
        Log(L"vpn: %s has no saved credentials; handing off to Windows dialler", name.c_str());
        return {VpnDial::Failed, VpnFailure::NoCredentials, 0};
    }

    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!done) {
        wipePassword();
        return {VpnDial::Failed, VpnFailure::Other, GetLastError()};
    }
    {
        std::lock_guard lk(g_dial.lock);
        g_dial.done = done;
        g_dial.armed = true;
        g_dial.finished = g_dial.up = false;
        g_dial.error = 0;
    }

    const ULONGLONG began = GetTickCount64();
    HRASCONN conn = nullptr;
    const DWORD started = RasDialW(nullptr, nullptr, &params, 0, reinterpret_cast<LPVOID>(&DialNotify), &conn);
    wipePassword(); // wipe immediately once RasDial has copied the credentials

    VpnDialResult result{VpnDial::Failed, VpnFailure::Other, started};
    if (started == 0 && conn) {
        DWORD which;
        if (stop) {
            HANDLE waits[2] = {stop, done};
            which = WaitForMultipleObjects(2, waits, FALSE, kDialMs);
        } else {
            which = WaitForSingleObject(done, kDialMs);
        }
        bool up = false;
        DWORD code = 0;
        {
            std::lock_guard lk(g_dial.lock);
            g_dial.armed = false;
            g_dial.finished = true; // a late notification does nothing now
            up = g_dial.up;
            code = g_dial.error;
            g_dial.done = nullptr;
        }
        const DWORD ms = DWORD(GetTickCount64() - began);
        if (which == WAIT_OBJECT_0 && stop) {
            RasHangUpW(conn);
            result = {VpnDial::Canceled, VpnFailure::None, 0};
            Log(L"vpn: dial of %s canceled after %lu ms", name.c_str(), ms);
        } else if (which == (stop ? WAIT_OBJECT_0 + 1 : WAIT_OBJECT_0) && up) {
            result = {VpnDial::Connected, VpnFailure::None, 0};
            Log(L"vpn: dial of %s connected after %lu ms", name.c_str(), ms);
        } else { // an error, a disconnect, or the time ran out: down again if it got up at all
            RasHangUpW(conn);
            const bool timedOut = which == WAIT_TIMEOUT;
            result = {VpnDial::Failed, ClassifyVpnError(code, timedOut), code};
            Log(L"vpn: dial of %s failed after %lu ms (wait 0x%lX, callback error %lu)", name.c_str(), ms, which, code);
        }
    } else {
        {
            std::lock_guard lk(g_dial.lock);
            g_dial.armed = false;
            g_dial.finished = true;
            g_dial.done = nullptr;
        }
        result = {VpnDial::Failed, ClassifyVpnError(started, false), started};
        Log(L"vpn: dial of %s could not start (%lu)", name.c_str(), started);
    }
    CloseHandle(done);
    return result;
}

bool HangupVpn(const std::wstring& name)
{
    for (const RASCONNW& c : ActiveConnections())
        if (_wcsicmp(name.c_str(), c.szEntryName) == 0) {
            const DWORD err = RasHangUpW(c.hrasconn);
            return err == 0 || err == ERROR_NO_CONNECTION;
        }
    return false;
}

void OpenVpnDialer(const std::wstring& name)
{
    const std::wstring args = FormatRasphoneDialArgs(name);
    if (args.empty())
        return;
    LaunchRequest req;
    req.target = RasphonePath();
    req.parameters = args;
    req.kind = LaunchTargetKind::Executable;
    req.privilege = LaunchPrivilege::ShellDefault;
    req.show = SW_SHOWNORMAL;
    Log(L"vpn: opening Windows dialler for %s", name.c_str());
    ShellLaunchAsync(std::move(req));
}

} // namespace atrium
