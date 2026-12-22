#include "shell/wsl_snapshot.h"

#include <winrt/base.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>

namespace atrium::filesearch::wsl {
namespace {

// Ask find for a depth-first listing inside Linux. Only the root is an absolute path.
// No shell, login scripts, user-entered search terms or network filesystem walk.
constexpr wchar_t kScan[] = LR"( --cd ~ --exec /usr/bin/find . -xdev -ignore_readdir_race -path . -exec /usr/bin/realpath -z . ; )"
                            LR"(-o ( -type d ( -name .* -o -name node_modules -o -name __pycache__ ) -prune ) )"
                            LR"(-o ( -type f -o -type d ) -printf "%d %y%s %T@ %f\0")";

bool Collect(HANDLE pipe, HANDLE process, HANDLE stop, std::string& out)
{
    constexpr size_t kMaxBytes = 64 * 1024 * 1024;
    const ULONGLONG deadline = GetTickCount64() + 15000;
    std::array<char, 65536> buf;
    while (GetTickCount64() < deadline && WaitForSingleObject(stop, 0) == WAIT_TIMEOUT) {
        DWORD available = 0;
        if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr))
            return GetLastError() == ERROR_BROKEN_PIPE;
        if (!available) {
            if (WaitForSingleObject(process, 5) == WAIT_OBJECT_0) {
                // The final write may have arrived between the peek and process exit.
                if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr) || !available)
                    return true;
            }
            continue;
        }
        DWORD read = 0;
        if (!ReadFile(pipe, buf.data(), std::min<DWORD>(available, DWORD(buf.size())), &read, nullptr) || out.size() + read > kMaxBytes)
            return false;
        out.append(buf.data(), read);
    }
    return false;
}

std::string RunWsl(const std::wstring& exe, const std::wstring& args, HANDLE stop)
{
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE reader = nullptr, writer = nullptr;
    if (!CreatePipe(&reader, &writer, &sa, 65536))
        return {};
    const winrt::handle pipe(reader);
    winrt::handle output(writer);
    const winrt::handle nul(CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr));
    if (!nul || !SetHandleInformation(reader, HANDLE_FLAG_INHERIT, 0))
        return {};

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdOutput = writer;
    si.StartupInfo.hStdInput = si.StartupInfo.hStdError = nul.get();
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
    std::vector<BYTE> attributes(bytes);
    si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
    if (!InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &bytes))
        return {};
    HANDLE handles[]{writer, nul.get()};
    std::wstring command = L"wsl.exe " + args;
    PROCESS_INFORMATION pi{};
    const bool started =
        UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, static_cast<void*>(handles), sizeof(handles), nullptr, nullptr) &&
        CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, &si.StartupInfo,
                       &pi);
    DeleteProcThreadAttributeList(si.lpAttributeList);
    if (!started)
        return {};
    const winrt::handle process(pi.hProcess);
    CloseHandle(pi.hThread);
    output.close();
    std::string out;
    if (!Collect(pipe.get(), process.get(), stop, out) || WaitForSingleObject(process.get(), 500) != WAIT_OBJECT_0) {
        TerminateProcess(process.get(), ERROR_CANCELLED);
        return {};
    }
    DWORD code = 0;
    if (!GetExitCodeProcess(process.get(), &code))
        return {};
    // find returns 1 if a subdirectory was unreadable. Keep the complete records
    // from accessible directories; AppendHome rejects truncated or unrelated data.
    if (code == 0 || (code == 1 && args.ends_with(kScan)))
        return out;
    return {};
}

bool UsableName(std::wstring_view name)
{
    return !name.empty() && name.back() != L'.' && name.back() != L' ' && name.find_first_of(L"\\/:*?\"<>|") == std::wstring_view::npos &&
           std::ranges::none_of(name, [](wchar_t c) { return c < 32 || c == 0xFFFD; });
}

std::string_view Next(std::string_view& input, char separator)
{
    const size_t end = input.find(separator);
    if (end == std::string_view::npos)
        return {};
    const auto part = input.substr(0, end);
    input.remove_prefix(end + 1);
    return part;
}

bool ParseNumber(std::string_view field, uint64_t& value)
{
    if (field.empty())
        return false;
    const auto [ptr, error] = std::from_chars(field.data(), field.data() + field.size(), value);
    return error == std::errc{} && ptr == field.data() + field.size();
}

// GNU find visits each directory before its children. Store only the current ancestor
// stack and the leaf names, retaining case-distinct Linux siblings.
bool AppendEntry(index::VolumeStore& store, std::vector<uint64_t>& parents, std::string_view record)
{
    uint64_t depth = 0, bytes = 0, seconds = 0;
    if (!ParseNumber(Next(record, ' '), depth) || depth == 0 || depth > parents.size())
        return false;
    const auto typeSize = Next(record, ' ');
    const auto time = Next(record, ' ');
    if (typeSize.empty() || (typeSize.front() != 'd' && typeSize.front() != 'f') || !ParseNumber(typeSize.substr(1), bytes) || time.empty())
        return false;
    const bool folder = typeSize.front() == 'd';
    const auto name = index::Utf8ToWide(record);
    parents.resize(size_t(depth));
    uint64_t id = 0;
    if (parents.back() && UsableName(name)) {
        constexpr uint64_t kUnixOffset = 11644473600ULL;
        const uint64_t mtime = ParseNumber(time.substr(0, time.find_first_of(".,")), seconds) ? (seconds + kUnixOffset) * 10000000ULL : 0;
        id = store.Size() + 2;
        store.AppendMftLink(id, parents.back(), name, folder ? index::kFlagFolder : 0, bytes, mtime);
    }
    if (folder)
        parents.push_back(id);
    return true;
}

} // namespace

std::vector<std::wstring> RunningNames(std::string_view output)
{
    // wsl --list is UTF-16LE by default, UTF-8 with WSL_UTF8=1.
    std::wstring names;
    if (output.find('\0') != std::string_view::npos) {
        if (output.size() % sizeof(wchar_t))
            return {};
        names.resize(output.size() / sizeof(wchar_t));
        std::memcpy(names.data(), output.data(), output.size());
    } else {
        names = index::Utf8ToWide(output);
    }
    std::vector<std::wstring> result;
    for (size_t i = 0; i < names.size();) {
        const size_t end = std::min(names.find_first_of(L"\r\n", i), names.size());
        const auto name = std::wstring_view(names).substr(i, end - i);
        if (UsableName(name) && name.front() != L'-' && name.find(L' ') == std::wstring_view::npos && !name.starts_with(L"docker-desktop") &&
            !name.starts_with(L"rancher-desktop"))
            result.emplace_back(name);
        i = end + 1;
    }
    return result;
}

bool AppendHome(Snapshot& stores, std::wstring_view distribution, std::string_view output)
{
    if (!UsableName(distribution))
        return false;
    auto home = Next(output, '\0');
    if (!home.starts_with('/') || home.size() <= 1)
        return false;
    std::wstring root = LR"(\\wsl.localhost\)" + std::wstring(distribution);
    while (!home.empty()) {
        home.remove_prefix(1);
        const auto segment = index::Utf8ToWide(home.substr(0, home.find('/')));
        if (!UsableName(segment))
            return false;
        root += L"\\" + segment;
        home.remove_prefix(std::min(home.size(), home.find('/')));
    }
    index::VolumeStore store(root, 1);
    std::vector<uint64_t> parents{1};
    while (!output.empty()) {
        const auto entry = Next(output, '\0');
        if (entry.empty() || !AppendEntry(store, parents, entry))
            return false;
    }
    stores.push_back(std::move(store));
    return true;
}

Snapshot ReadHomes(HANDLE stop)
{
    Snapshot homes;
    wchar_t system[MAX_PATH]{};
    const UINT len = GetSystemDirectoryW(system, MAX_PATH);
    if (!len || len >= MAX_PATH || !WslInstalled())
        return homes;
    const std::wstring exe = std::wstring(system) + L"\\wsl.exe";
    for (const auto& name : RunningNames(RunWsl(exe, L"--list --running --quiet", stop))) {
        if (WaitForSingleObject(stop, 0) != WAIT_TIMEOUT)
            break;
        AppendHome(homes, name, RunWsl(exe, L"--distribution " + name + kScan, stop));
    }
    return homes;
}

} // namespace atrium::filesearch::wsl

namespace atrium::filesearch {

bool WslInstalled()
{
    return RegGetValueW(HKEY_CURRENT_USER, LR"(Software\Microsoft\Windows\CurrentVersion\Lxss)", L"DefaultDistribution", RRF_RT_REG_SZ, nullptr, nullptr,
                        nullptr) == ERROR_SUCCESS;
}

} // namespace atrium::filesearch
