#include "shell/program_info.h"

#include "shell/icon_pack.h"
#include "shell/shell_icon.h"

#include <windows.h>

#include <vector>

namespace atrium {

std::wstring ProgramName(const std::wstring& path)
{
    DWORD handle = 0, size = GetFileVersionInfoSizeW(path.c_str(), &handle);
    if (size) {
        std::vector<BYTE> data(size);
        struct Lang {
            WORD language, codepage;
        }* langs = nullptr;
        UINT bytes = 0;
        if (GetFileVersionInfoW(path.c_str(), 0, size, data.data()) &&
            VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&langs), &bytes) && bytes >= sizeof(Lang)) {
            wchar_t key[64];
            swprintf_s(key, L"\\StringFileInfo\\%04x%04x\\FileDescription", langs[0].language, langs[0].codepage);
            wchar_t* text = nullptr;
            UINT len = 0;
            if (VerQueryValueW(data.data(), key, reinterpret_cast<void**>(&text), &len) && text && len > 1 && text[0])
                return text;
        }
    }
    size_t slash = path.find_last_of(L"\\/");
    std::wstring file = slash == std::wstring::npos ? path : path.substr(slash + 1);
    size_t dot = file.rfind(L'.');
    return dot == std::wstring::npos ? file : file.substr(0, dot);
}

IconImage ProgramIcon(const std::wstring& key, const std::wstring& path, const std::wstring& name, int px, const std::shared_ptr<IconPack>& pack)
{
    IconImage icon;
    if (pack) {
        IconPackIdentity identity;
        identity.exePath = path;
        identity.path = path;
        identity.name = name;
        if (!key.empty() && key[0] != L'#' && key.find_first_of(L"\\/") == std::wstring::npos && (key.size() <= 2 || key[1] != L':'))
            identity.aumid = key;
        if (const std::wstring file = pack->FileFor(identity); !file.empty())
            icon = pack->Image(file, px);
    }
    if (icon.Empty())
        LoadShellImage(path, px, icon);
    return icon;
}

} // namespace atrium
