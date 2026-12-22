// The system's VPN connections: the phonebook Windows' own VPN settings keeps (rasphone.pbk), read,
// dialed and hung up with RAS (rasapi32) for the control centre's VPN page. The same source
// Get-VpnConnection reads; a dial uses the entry's saved credentials, as rasdial does, and hands off
// to Windows' own dialler (rasphone.exe) when credentials are missing or rejected so Atrium never
// handles a password the user types. Every RAS call may block: run on a worker thread (MTA), never
// on the UI thread.
#pragma once

#include <windows.h>

#include <string>
#include <string_view>
#include <vector>

namespace atrium {

// One connection in the phonebook, marked whether it is up now.
struct VpnEntry {
    std::wstring name;
    bool connected = false;
};

// The phonebook's entries with the ones up now marked; empty when it cannot be read.
std::vector<VpnEntry> ListVpns();

// Subscribes `event` to system-wide RAS connect and disconnect notices (RasConnectionNotification).
bool WatchVpnChanges(HANDLE event);

// Result of waiting on the VPN worker's wake event and optional RAS notification event.
enum class VpnWake { Task, Changed, Error };
VpnWake WaitForVpnWake(HANDLE wake, HANDLE rasEvent);

// How a dial ended.
enum class VpnDial { Connected, Failed, Canceled };

// Plain reason a dial failed, mapped from RAS error codes for the VPN row's state line.
enum class VpnFailure {
    None,
    NoCredentials,     // no saved credentials, or RAS needs interactive sign-in
    Auth,              // wrong user name or password
    ServerUnreachable, // server did not respond, refused, or name could not resolve
    Other,             // any other error
};

struct VpnDialResult {
    VpnDial status = VpnDial::Failed;
    VpnFailure failure = VpnFailure::Other;
    DWORD rasError = 0;
};

// Pure helpers (unit-tested without RAS):
VpnFailure ClassifyVpnError(DWORD rasError, bool timedOut = false);
bool VpnFailureNeedsDialer(VpnFailure failure);
std::wstring FormatRasphoneDialArgs(std::wstring_view entryName);

// Dials `name`, waiting for `stop` and at most 45 seconds; Canceled: the stop was set and the
// connection was hung up again, Failed: missing credentials, an error, a disconnect or a timeout.
VpnDialResult DialVpn(const std::wstring& name, HANDLE stop);
// Takes the entry's connection down (RasHangUp, whoever dialed it); false when it was not up.
bool HangupVpn(const std::wstring& name);
// Starts Windows' own dialler (`rasphone.exe -d "<name>"`) so Windows asks for credentials itself.
void OpenVpnDialer(const std::wstring& name);

} // namespace atrium
