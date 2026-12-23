// A running program as the user knows it: its name and its icon, from the path of its .exe.
#pragma once

#include "icon_image.h"

#include <memory>
#include <string>

namespace atrium {

class IconPack;

// The description in the program's version information, else its file name.
std::wstring ProgramName(const std::wstring& path);
// The active icon pack's picture (docs/ICON-PACKS.md), else the Windows icon. `key`: the program's
// folded path, or its AUMID. Any thread.
IconImage ProgramIcon(const std::wstring& key, const std::wstring& path, const std::wstring& name, int px, const std::shared_ptr<IconPack>& pack);

} // namespace atrium
